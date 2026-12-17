/*
 * helmsmanctl — the command-line client for the control socket.
 *
 * Deliberately dumb: one connection, one command, print the reply. Anything
 * that needs state (waiting, retrying, subscribing) belongs in the manager,
 * where the state actually lives.
 */
#include "helmsman/compat.h"
#include "helmsman/control.h"
#include "helmsman/version.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/un.h>

/* A verb plus at most two fields: the widest command the protocol defines. */
#define HS_CTL_CMD_ARGS 2

static void usage(FILE *out)
{
    (void)fprintf(out,
        "usage: helmsmanctl [--socket=PATH] <command> [args...]\n"
        "\n"
        "commands:\n"
        "  list                 one line per unit\n"
        "  list-jobs            the requests the manager has not answered yet\n"
        "  list-done [n]        how the last n (at most 16) requests and\n"
        "                       activations ended\n"
        "  cancel <id>          refuse the answer job <id> is owed\n"
        "  list-sockets         address, unit, service, mode and owner\n"
        "  status <unit>        state, reason, pid, restarts\n"
        "  start <unit>         start it and what it requires\n"
        "  stop <unit>          stop it and what requires it\n"
        "  restart <unit>       stop, then start\n"
        "  signal <unit> <sig>  send a signal, e.g. TERM, SIGKILL or 15\n"
        "  setenv NAME=VALUE    set a variable for services started later\n"
        "  unsetenv <name>      remove one\n"
        "  env                  list them\n"
        "  load <path>          add a unit from a file, do not start it\n"
        "  unload <unit>        remove a stopped unit nothing depends on\n"
        "  enable <unit>        link it into each WantedBy= directory\n"
        "  disable <unit>       remove those links\n"
        "  mask <unit>          switch a unit off with a link to /dev/null\n"
        "  unmask <unit>        undo mask\n"
        "  reload               re-read the unit directories\n"
        "  catlog <unit> [n]    the last n bytes it wrote (default 4096)\n"
        "  subscribe            print state changes as they happen\n"
        "  shutdown             stop everything and exit\n"
        "  version              protocol and version\n");
}

static int connect_to(const char *path)
{
    struct sockaddr_un addr;
    int fd;

    if (strlen(path) >= sizeof(addr.sun_path)) {
        (void)fprintf(stderr, "helmsmanctl: socket path too long\n");
        return -1;
    }
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        (void)fprintf(stderr, "helmsmanctl: socket: %s\n", strerror(errno));
        return -1;
    }
    (void)memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    (void)memcpy(addr.sun_path, path, strlen(path));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        (void)fprintf(stderr, "helmsmanctl: connect %s: %s\n", path,
                      strerror(errno));
        (void)close(fd);
        return -1;
    }
    return fd;
}

/* Reads one line. Returns 0 on success, -1 on error, -2 on EOF. */
static int read_line(int fd, char *buf, size_t cap)
{
    size_t used = 0;

    while (used + 1 < cap) {
        char ch;
        ssize_t got = read(fd, &ch, 1);

        if (got == 0)
            return used > 0 ? 0 : -2;
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (ch == '\n') {
            buf[used] = '\0';
            return 0;
        }
        buf[used++] = ch;
    }
    buf[used] = '\0';
    return 0;
}

static int send_line(int fd, const char *line)
{
    size_t len = strlen(line);
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, line + off, len - off);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

/*
 * Reads replies until DONE or FAILED. A DATA line is part of a longer answer
 * (`catlog`): it is decoded and written straight to stdout, so the log a
 * service wrote comes out byte for byte. The DONE summary of such an answer
 * goes to stderr -- it describes the transfer, not the log.
 */
static int emit_reply(int fd, char *reply, size_t cap)
{
    char text[HS_CTL_LINE_MAX];
    bool streamed = false;
    int rc;

    for (;;) {
        const char *payload;

        rc = read_line(fd, reply, cap);
        if (rc != 0) {
            (void)fprintf(stderr, "helmsmanctl: no reply\n");
            return 1;
        }
        if (strncmp(reply, "DATA ", 5) == 0) {
            /* "DATA <id> <chunk>": the id is skipped here, the chunk is what
             * carries the bytes the service wrote. */
            const char *chunk = strchr(reply + 5, ' ');

            if (chunk) {
                size_t n = hs_ctl_unescape(text, sizeof(text), chunk + 1,
                                           strlen(chunk + 1));

                if (n > 0)
                    (void)fwrite(text, 1, n, stdout);
            }
            streamed = true;
            continue;
        }
        if (strncmp(reply, "DONE ", 5) == 0) {
            payload = strchr(reply + 5, ' ');

            if (streamed) {
                (void)fflush(stdout);
                (void)fprintf(stderr, "%s\n", payload ? payload + 1 : "ok");
            } else {
                (void)printf("%s\n", payload ? payload + 1 : "ok");
            }
            return 0;
        }
        if (strncmp(reply, "FAILED ", 7) == 0) {
            const char *reason = strchr(reply + 7, ' ');

            (void)fprintf(stderr, "helmsmanctl: %s\n",
                          reason ? reason + 1 : reply);
            return 1;
        }
        (void)fprintf(stderr, "helmsmanctl: unexpected reply: %s\n", reply);
        return 1;
    }
}

/*
 * `subscribe`: after its DONE the connection keeps talking -- one EVENT line
 * per state change, for as long as both ends live. Ctrl-C closes the socket,
 * which the manager sees as an ordinary disconnect; there is nothing to clean
 * up on its side.
 */
static int stream_events(int fd)
{
    char line[HS_CTL_LINE_MAX];

    for (;;) {
        int rc = read_line(fd, line, sizeof(line));

        if (rc == -2)
            return 0; /* the manager went away: that is the end */
        if (rc != 0) {
            (void)fprintf(stderr, "helmsmanctl: lost the connection\n");
            return 1;
        }
        (void)printf("%s\n", line);
        (void)fflush(stdout);
    }
}

int main(int argc, char **argv)
{
    const char *path = HS_CTL_DEFAULT_PATH;
    char line[HS_CTL_LINE_MAX];
    char reply[HS_CTL_LINE_MAX];
    const char *verb = NULL;
    const char *args[HS_CTL_CMD_ARGS];
    size_t nargs = 0;
    int fd;
    int i;
    int rc;

    /* A subscriber's output is a stream, and whoever reads it may be a pipe:
     * line buffering means each EVENT is out before the next one happens. */
    (void)setvbuf(stdout, NULL, _IOLBF, 0);

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        }
        if (strcmp(argv[i], "--version") == 0) {
            (void)printf("helmsmanctl %s\n", HS_VERSION);
            return 0;
        }
        if (strncmp(argv[i], "--socket=", 9) == 0) {
            path = argv[i] + 9;
            continue;
        }
        if (!verb)
            verb = argv[i];
        else if (nargs < HS_CTL_CMD_ARGS)
            args[nargs++] = argv[i];
        else {
            (void)fprintf(stderr, "helmsmanctl: too many arguments\n");
            return 2;
        }
    }
    if (!verb) {
        usage(stderr);
        return 2;
    }

    fd = connect_to(path);
    if (fd < 0)
        return 1;

    /* Handshake first: a manager that is not speaking our protocol says so
     * before we send anything that could be misread as a command. */
    if (send_line(fd, "HELMSMAN 1\n") != 0 ||
        read_line(fd, reply, sizeof(reply)) != 0 || strncmp(reply, "OK ", 3) != 0) {
        (void)fprintf(stderr, "helmsmanctl: handshake failed%s%s\n",
                      reply[0] ? ": " : "", reply[0] ? reply : "");
        (void)close(fd);
        return 1;
    }

    {
        size_t used;
        size_t k;
        int n = snprintf(line, sizeof(line), "%s", verb);

        if (n < 0 || (size_t)n >= sizeof(line)) {
            (void)fprintf(stderr, "helmsmanctl: command too long\n");
            (void)close(fd);
            return 2;
        }
        used = (size_t)n;
        for (k = 0; k < nargs; k++) {
            n = snprintf(line + used, sizeof(line) - used, " %s", args[k]);
            if (n < 0 || (size_t)(used + (size_t)n) + 1 >= sizeof(line)) {
                (void)fprintf(stderr, "helmsmanctl: command too long\n");
                (void)close(fd);
                return 2;
            }
            used += (size_t)n;
        }
        line[used++] = '\n';
        line[used] = '\0';
    }
    if (send_line(fd, line) != 0) {
        (void)fprintf(stderr, "helmsmanctl: write failed\n");
        (void)close(fd);
        return 1;
    }

    rc = emit_reply(fd, reply, sizeof(reply));
    if (rc == 0 && strcmp(verb, "subscribe") == 0)
        rc = stream_events(fd);
    (void)close(fd);
    return rc;
}
