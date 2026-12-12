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

/* Same background as the definition in socket.c: the kernel has it, the libc
 * hides it without _GNU_SOURCE. */
#ifndef SO_PASSCRED
#define SO_PASSCRED 16
#endif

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

/* For text that must be refused: the loader's return code is part of what is
 * being tested elsewhere, here only the diagnosis matters. */
static void load_socket_bad(const char *text, struct hs_service_config *cfg,
                            struct hs_diag_list *diags)
{
    hs_service_config_init(cfg);
    hs_diag_init(diags);
    (void)hs_unit_load_kind(text, strlen(text), cfg, HS_UNIT_SOCKET, diags);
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
    HS_REQUIRE(has_error(&diags, "belong in a .socket unit"));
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
    HS_REQUIRE(hs_socket_bind("nonsense", true, NULL, &fd, NULL, NULL) == -EINVAL);
    HS_REQUIRE(hs_socket_bind("", true, NULL, &fd, NULL, NULL) == -EINVAL);
    /* A port that is not a port. */
    HS_REQUIRE(hs_socket_bind("127.0.0.1:", true, NULL, &fd, NULL, NULL) == -EINVAL);
    HS_REQUIRE(hs_socket_bind("127.0.0.1:http", true, NULL, &fd, NULL, NULL) == -EINVAL);
    HS_REQUIRE(hs_socket_bind("127.0.0.1:70000", true, NULL, &fd, NULL, NULL) == -EINVAL);
    /* A path that cannot fit into sun_path. */
    {
        char long_path[160];

        memset(long_path, 'a', sizeof(long_path) - 8);
        long_path[0] = '/';
        (void)strcpy(long_path + sizeof(long_path) - 8, ".sock");
        HS_REQUIRE(hs_socket_bind(long_path, true, NULL, &fd, NULL, NULL) ==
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
    HS_REQUIRE(hs_socket_bind(path, true, NULL, &fd, NULL, NULL) == 0);
    HS_REQUIRE(fd >= 3);
    HS_REQUIRE(fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode));
    HS_REQUIRE(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
    HS_REQUIRE(getenv("LISTEN_FDS") == NULL);
    (void)close(fd);
    fd = -1;

    /* SocketMode: reachable by anyone who can reach the directory. */
    {
        struct hs_socket_opts anyone = { .mode = 0666 };

        HS_REQUIRE(hs_socket_bind(path, false, &anyone, &fd, NULL, NULL) == 0);
    }
    HS_REQUIRE(stat(path, &st) == 0 && (st.st_mode & 0777) == 0666);
    (void)close(fd);
    fd = -1;

    /* The octal spelling, which is what a systemd unit file says. */
    {
        struct hs_socket_opts group = { .mode = 0660 };

        HS_REQUIRE(hs_socket_bind(path, true, &group, &fd, NULL, NULL) == 0);
    }
    HS_REQUIRE(stat(path, &st) == 0 && (st.st_mode & 0777) == 0660);
    (void)close(fd);
    fd = -1;

    /* A port on the loopback: 0 asks the kernel for a free one, which is the
     * only spelling a test can use twice. */
    HS_REQUIRE(hs_socket_bind("127.0.0.1:0", true, NULL, &fd, NULL, NULL) == 0);
    HS_REQUIRE(fcntl(fd, F_GETFL) >= 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK));
    (void)close(fd);
    fd = -1;

    /* A regular file where the socket belongs is not a leftover: refusing is
     * the only answer that does not delete someone else's file. */
    {
        FILE *f;

        (void)unlink(path); /* a clean start: the last bind left a file */
        f = fopen(path, "wb");

        HS_REQUIRE(f != NULL);
        (void)fputs("not a socket\n", f);
        (void)fclose(f);
        HS_EQ_I64(hs_socket_bind(path, true, NULL, &fd, NULL, NULL), -EEXIST);
        HS_REQUIRE(stat(path, &st) == 0 && !S_ISSOCK(st.st_mode));
        (void)unlink(path);
    }

    /* A socket left by a previous run is ours to take over. */
    {
        struct sockaddr_un sa;
        size_t len = strlen(path);
        int old = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

        HS_REQUIRE(old >= 0);
        HS_REQUIRE(len < sizeof(sa.sun_path));
        (void)memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        (void)memcpy(sa.sun_path, path, len + 1);
        HS_REQUIRE(bind(old, (struct sockaddr *)&sa, sizeof(sa)) == 0);
        HS_REQUIRE(hs_socket_bind(path, true, NULL, &fd, NULL, NULL) == 0);
        (void)close(fd);
        (void)close(old);
        fd = -1;
    }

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
    HS_REQUIRE(hs_socket_bind("@hs-test-abstract", true, NULL, &fd, NULL, NULL) == 0);
    (void)close(fd);
    fd = -1;

    /* A bracket that does not close, and a host that is not an address. */
    HS_REQUIRE(hs_socket_bind("[::1:0", true, NULL, &fd, NULL, NULL) == -EINVAL);
    HS_REQUIRE(hs_socket_bind("not.an.address:80", true, NULL, &fd, NULL, NULL) ==
               -EINVAL);

    /* Two listeners on one port: the second bind is what proves the error
     * path keeps the first descriptor intact and closes nothing it does not
     * own. */
    HS_REQUIRE(hs_socket_bind("127.0.0.1:0", true, NULL, &fd, NULL, NULL) == 0);
    HS_REQUIRE(getsockname(fd, (struct sockaddr *)&sa, &slen) == 0);
    (void)snprintf(bound_port, sizeof(bound_port), "127.0.0.1:%u",
                   (unsigned)ntohs(sa.sin_port));
    HS_REQUIRE(hs_socket_bind(bound_port, true, NULL, &second, NULL, NULL) ==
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

/* The parts of [Socket] beyond the address: the mode (octal, with the boolean
 * spelling still understood), ownership, and the three socket options. */
static void modes_owners_options(void)
{
    char dir[] = "/tmp/hsoptsXXXXXX";
    char path[128];
    char me[32];
    struct hs_socket_opts opts;
    struct stat st;
    int fd = -1;
    int on = 0;
    socklen_t olen = sizeof(on);

    HS_REQUIRE(mkdtemp(dir) != NULL);
    (void)snprintf(path, sizeof(path), "%s/s", dir);
    (void)snprintf(me, sizeof(me), "%u", (unsigned)getuid());

    /* Ownership by number, which is the one name every system has. */
    opts.mode = 0600;
    opts.user = me;
    opts.group = NULL;
    opts.reuse_port = false;
    opts.free_bind = false;
    opts.pass_credentials = false;
    HS_REQUIRE(hs_socket_bind(path, true, &opts, &fd, NULL, NULL) == 0);
    HS_REQUIRE(stat(path, &st) == 0);
    HS_REQUIRE(st.st_uid == getuid());
    HS_REQUIRE((st.st_mode & 0777) == 0600);
    (void)close(fd);
    (void)unlink(path);
    fd = -1;

    /* A user that does not exist is a bind failure, not a socket owned by
     * root because the chown was skipped. */
    opts.user = "no-such-user-helmsman";
    HS_REQUIRE(hs_socket_bind(path, true, &opts, &fd, NULL, NULL) < 0);
    HS_REQUIRE(fd == -1);
    /* The file it created before failing must not be left behind. */
    HS_REQUIRE(stat(path, &st) != 0);
    opts.user = NULL;

    /* SO_PASSCRED: the service can then read who connected. */
    opts.pass_credentials = true;
    HS_REQUIRE(hs_socket_bind(path, true, &opts, &fd, NULL, NULL) == 0);
    HS_REQUIRE(getsockopt(fd, SOL_SOCKET, SO_PASSCRED, &on, &olen) == 0);
    HS_REQUIRE(on == 1);
    (void)close(fd);
    (void)unlink(path);
    opts.pass_credentials = false;
    fd = -1;

    /* IP_FREEBIND: an address that is not on this machine. 192.0.2.0/24 is
     * reserved for documentation and will not come up by accident. */
    opts.free_bind = true;
    HS_REQUIRE(hs_socket_bind("192.0.2.1:0", true, &opts, &fd, NULL, NULL) == 0);
    (void)close(fd);
    fd = -1;
    opts.free_bind = false;
    HS_REQUIRE(hs_socket_bind("192.0.2.1:0", true, &opts, &fd, NULL, NULL) ==
               -EADDRNOTAVAIL);
    HS_REQUIRE(fd == -1);

    /* SO_REUSEPORT: two descriptors, one port, both listening. */
    {
        struct sockaddr_in sa;
        socklen_t slen = sizeof(sa);
        char port[64];
        int a = -1;
        int b = -1;

        opts.reuse_port = true;
        HS_REQUIRE(hs_socket_bind("127.0.0.1:0", true, &opts, &a, NULL, NULL) == 0);
        HS_REQUIRE(getsockname(a, (struct sockaddr *)&sa, &slen) == 0);
        (void)snprintf(port, sizeof(port), "127.0.0.1:%u",
                       (unsigned)ntohs(sa.sin_port));
        HS_REQUIRE(hs_socket_bind(port, true, &opts, &b, NULL, NULL) == 0);
        (void)close(a);
        (void)close(b);
    }

    (void)rmdir(dir);
}

/* The keys that shape the listener rather than name it: the mode, the owner,
 * the service it starts, and the three socket options. */
static void socket_keys(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    load_socket("[Socket]\nListenStream=/run/x.sock\n"
                "SocketMode=0660\nSocketUser=daemon\nSocketGroup=daemon\n"
                "Service=other\nReusePort=true\nFreeBind=yes\n"
                "PassCredentials=on\n",
                HS_UNIT_SOCKET, &cfg, &diags);
    HS_REQUIRE(diags.errors == 0);
    HS_REQUIRE(cfg.socket_mode == 0660);
    HS_REQUIRE(strcmp(cfg.socket_user, "daemon") == 0);
    HS_REQUIRE(strcmp(cfg.socket_group, "daemon") == 0);
    /* Kept as written; the suffix is added where the name is used. */
    HS_REQUIRE(strcmp(cfg.service, "other") == 0);
    HS_REQUIRE(cfg.reuse_port);
    HS_REQUIRE(cfg.free_bind);
    HS_REQUIRE(cfg.pass_credentials);
    hs_service_config_free(&cfg);

    /* The mode defaults to 0600: a listener the manager creates is a
     * privileged object, and a socket nobody asked about is not world
     * writable. */
    load_socket("[Socket]\nListenStream=/run/x.sock\n", HS_UNIT_SOCKET,
                &cfg, &diags);
    HS_REQUIRE(cfg.socket_mode == 0600);
    HS_REQUIRE(cfg.service == NULL);
    HS_REQUIRE(!cfg.reuse_port && !cfg.free_bind && !cfg.pass_credentials);
    hs_service_config_free(&cfg);

    /* The boolean spelling is what helmsman used before the key took a mode;
     * a file that says true must keep meaning 0666. */
    load_socket("[Socket]\nListenStream=/run/x.sock\nSocketMode=true\n",
                HS_UNIT_SOCKET, &cfg, &diags);
    HS_REQUIRE(cfg.socket_mode == 0666);
    hs_service_config_free(&cfg);

    load_socket("[Socket]\nListenStream=/run/x.sock\nSocketMode=false\n",
                HS_UNIT_SOCKET, &cfg, &diags);
    HS_REQUIRE(cfg.socket_mode == 0600);
    hs_service_config_free(&cfg);

    load_socket("[Socket]\nListenStream=/run/x.sock\nSocketMode=0777\n",
                HS_UNIT_SOCKET, &cfg, &diags);
    HS_REQUIRE(cfg.socket_mode == 0777);
    hs_service_config_free(&cfg);

    /* Not octal, or wider than a mode: refused with the line number rather
     * than silently read as something else. 0680 fails on the 8, 10000 on the
     * width. */
    load_socket_bad("[Socket]\nListenStream=/run/x.sock\nSocketMode=0680\n",
                            &cfg, &diags);
    HS_REQUIRE(has_error(&diags, "expected an octal mode"));
    hs_service_config_free(&cfg);

    load_socket_bad("[Socket]\nListenStream=/run/x.sock\nSocketMode=10000\n",
                            &cfg, &diags);
    HS_REQUIRE(has_error(&diags, "expected an octal mode"));
    hs_service_config_free(&cfg);

    /* Service= names a service, and only a service: pointing a socket at
     * another trigger is a loop waiting to be written. */
    load_socket_bad("[Socket]\nListenStream=/run/x.sock\nService=x.socket\n",
                            &cfg, &diags);
    HS_REQUIRE(has_error(&diags, "Service= must name a service"));
    hs_service_config_free(&cfg);

    load_socket_bad("[Socket]\nListenStream=/run/x.sock\nService=x.timer\n",
                            &cfg, &diags);
    HS_REQUIRE(has_error(&diags, "Service= must name a service"));
    hs_service_config_free(&cfg);

    /* A path is not a unit name: it could never resolve, and accepting it
     * would put the mistake at the first connection instead of at load. */
    load_socket_bad("[Socket]\nListenStream=/run/x.sock\n"
                            "Service=../outside.service\n",
                            &cfg, &diags);
    HS_REQUIRE(has_error(&diags, "Service= must be a unit name"));
    hs_service_config_free(&cfg);
}

int main(int argc, char **argv)
{
    const struct hs_test_case cases[] = {
        { "names", names },
        { "kind-rules", kind_rules },
        { "bind-errors", bind_errors },
        { "bind-works", bind_works },
        { "bind-more", bind_more },
        { "socket-keys", socket_keys },
        { "modes-owners-options", modes_owners_options },
        { "nothing-to-do", nothing_to_do },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
