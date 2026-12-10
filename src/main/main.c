/*
 * helmsman — PID 1 service manager. M0 skeleton: argument handling, PID 1
 * check, signal plumbing through signalfd, event loop, exit.
 *
 * Everything real (units, supervision, early boot) lands in later milestones;
 * what exists here is the part every later milestone stands on.
 */
#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/file.h"
#include "helmsman/log.h"
#include "helmsman/loop.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"
#include "helmsman/version.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <sys/signalfd.h>

struct options {
    enum hs_log_level level;
    bool allow_non_pid1;
    const char *unit_path;
};

struct runtime {
    struct hs_loop *loop;
    int signal_fd;
    uint64_t started_msec;
    struct hs_supervisor *sup;
    struct hs_service *svc; /* --unit mode only */
};

static void usage(FILE *out)
{
    (void)fprintf(out,
        "usage: helmsman [options]\n"
        "\n"
        "options:\n"
        "  --log-level=err|warn|notice|info|debug  console verbosity (default: info)\n"
        "  --allow-non-pid1                        run outside PID 1 (development only)\n"
        "  --unit=FILE                             supervise one unit (development only)\n"
        "  --version                               print version and exit\n"
        "  --help                                  print this text and exit\n");
}

static bool parse_log_level(const char *text, enum hs_log_level *out)
{
    static const struct {
        const char *name;
        enum hs_log_level level;
    } table[] = {
        { "err", HS_LOG_ERR },
        { "warn", HS_LOG_WARN },
        { "notice", HS_LOG_NOTICE },
        { "info", HS_LOG_INFO },
        { "debug", HS_LOG_DEBUG },
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(table); i++) {
        if (strcmp(text, table[i].name) == 0) {
            *out = table[i].level;
            return true;
        }
    }
    return false;
}

/*
 * Returns HS_PARSE_CONTINUE, or the process exit status for --help/--version
 * and for bad input.
 */
#define HS_PARSE_CONTINUE (-1)

static int parse_args(int argc, char **argv, struct options *opts)
{
    int i;

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            usage(stdout);
            return 0;
        }
        if (strcmp(arg, "--version") == 0) {
            (void)printf("helmsman %s\n", HS_VERSION);
            return 0;
        }
        if (strcmp(arg, "--allow-non-pid1") == 0) {
            opts->allow_non_pid1 = true;
            continue;
        }
        if (strncmp(arg, "--unit=", 7) == 0) {
            opts->unit_path = arg + 7;
            continue;
        }
        if (strncmp(arg, "--log-level=", 12) == 0) {
            if (!parse_log_level(arg + 12, &opts->level)) {
                (void)fprintf(stderr, "helmsman: unknown log level: %s\n", arg + 12);
                return 2;
            }
            continue;
        }
        (void)fprintf(stderr, "helmsman: unknown option: %s\n", arg);
        usage(stderr);
        return 2;
    }
    return HS_PARSE_CONTINUE;
}

static void on_signal(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct runtime *rt = user;
    struct signalfd_siginfo info;
    ssize_t got;

    (void)events;
    (void)fd;

    got = read(rt->signal_fd, &info, sizeof(info));
    if (got != (ssize_t)sizeof(info)) {
        hs_log(HS_LOG_WARN, "short read on signal fd (%zd bytes)", got);
        return;
    }

    switch ((int)info.ssi_signo) {
    case SIGTERM:
        hs_log(HS_LOG_NOTICE, "received SIGTERM, shutting down");
        break;
    case SIGINT:
        hs_log(HS_LOG_NOTICE, "received SIGINT, shutting down");
        break;
    case SIGHUP:
        hs_log(HS_LOG_NOTICE, "received SIGHUP, reload not implemented yet");
        return;
    default:
        hs_log(HS_LOG_NOTICE, "received signal %d", (int)info.ssi_signo);
        break;
    }
    if (rt->sup) {
        /* Let the children go down first; the loop quits when the last one is
         * reaped. Quitting now would orphan them mid-shutdown. */
        hs_supervisor_set_quit_when_idle(rt->sup, true);
        hs_supervisor_shutdown(rt->sup);
        return;
    }
    hs_loop_quit(loop);
}

static int install_signal_source(struct runtime *rt)
{
    sigset_t mask;
    int fd;
    int rc;

    (void)sigemptyset(&mask);
    (void)sigaddset(&mask, SIGTERM);
    (void)sigaddset(&mask, SIGINT);
    (void)sigaddset(&mask, SIGHUP);

    /* Block first, then read through signalfd: no handler, no async-signal
     * unsafe code, nothing that can run between two loop iterations. */
    if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0)
        return -errno;

    fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (fd < 0)
        return -errno;

    rc = hs_loop_add_fd(rt->loop, fd, HS_EV_IN, on_signal, rt, NULL);
    if (rc < 0) {
        (void)close(fd);
        return rc;
    }
    rt->signal_fd = fd;
    return 0;
}

/*
 * Development mode: load one unit, supervise it, exit when it is done.
 * The full multi-service manager arrives with the dependency graph (M2).
 */
static int run_single_unit(struct runtime *rt, const char *path)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    struct hs_service *svc;
    char name[HS_SERVICE_NAME_MAX];
    char *text;
    size_t len = 0;
    size_t i;
    int rc;

    text = hs_file_read(path, 1024 * 1024, &len);
    if (!text) {
        hs_log_errno(HS_LOG_ERR, errno, "cannot read unit %s", path);
        return 1;
    }
    hs_service_config_init(&cfg);
    rc = hs_unit_load(text, len, &cfg, &diags);
    free(text);
    if (diags.count > 0) {
        for (i = 0; i < diags.count; i++)
            (void)fprintf(stderr, "%s:%u: %s: %s\n", path,
                          diags.items[i].lineno,
                          diags.items[i].severity == HS_DIAG_ERROR ? "error"
                                                                   : "warning",
                          diags.items[i].message);
    }
    if (rc != 0) {
        hs_log(HS_LOG_ERR, "unit %s rejected", path);
        hs_service_config_free(&cfg);
        return 2;
    }
    if (!rt->sup && hs_supervisor_new(rt->loop, &rt->sup) != 0) {
        hs_log_errno(HS_LOG_ERR, errno, "cannot create supervisor");
        hs_service_config_free(&cfg);
        return 1;
    }
    hs_unit_name_from_path(path, name, sizeof(name));
    svc = hs_service_create(rt->sup, name);
    if (!svc) {
        hs_log_errno(HS_LOG_ERR, errno, "cannot create service %s", name);
        hs_service_config_free(&cfg);
        return 1;
    }
    /* Ownership of the config moves into the service. */
    svc->cfg = cfg;
    rt->svc = svc;

    rc = hs_supervisor_start(rt->sup, svc);
    hs_supervisor_set_quit_when_idle(rt->sup, true);
    if (rc != 0 && rc != -EBUSY)
        return 1;
    return 0;
}

int main(int argc, char **argv)
{
    struct options opts = {
        .level = HS_LOG_INFO,
        .allow_non_pid1 = false,
    };
    struct runtime rt;
    int rc;

    rc = parse_args(argc, argv, &opts);
    if (rc != HS_PARSE_CONTINUE)
        return rc;

    hs_log_set_level(opts.level);

    if (getpid() != 1 && !opts.allow_non_pid1) {
        (void)fprintf(stderr,
                      "helmsman: refusing to run as pid %ld; PID 1 only "
                      "(use --allow-non-pid1 for development)\n",
                      (long)getpid());
        return 1;
    }

    memset(&rt, 0, sizeof(rt));
    rt.signal_fd = -1;
    rt.started_msec = hs_clock_monotonic_msec();

    rt.loop = hs_loop_new();
    if (!rt.loop) {
        hs_log_errno(HS_LOG_ERR, errno, "cannot create event loop");
        return 1;
    }

    rc = install_signal_source(&rt);
    if (rc < 0) {
        hs_log_errno(HS_LOG_ERR, -rc, "cannot install signal source");
        hs_loop_destroy(rt.loop);
        return 1;
    }

    hs_log(HS_LOG_INFO, "helmsman %s starting as pid %ld (monotonic %llu ms)",
           HS_VERSION, (long)getpid(), (unsigned long long)rt.started_msec);

    if (opts.unit_path) {
        if (!opts.allow_non_pid1) {
            hs_log(HS_LOG_WARN, "--unit is a development mode; "
                                "add --allow-non-pid1 to use it");
            hs_loop_destroy(rt.loop);
            return 2;
        }
        rc = run_single_unit(&rt, opts.unit_path);
        if (rc != 0) {
            if (rt.sup)
                hs_supervisor_free(rt.sup);
            hs_loop_destroy(rt.loop);
            return rc;
        }
    }

    rc = hs_loop_run(rt.loop);
    if (rc < 0)
        hs_log_errno(HS_LOG_ERR, -rc, "event loop failed");

    hs_log(HS_LOG_INFO, "exiting after %llu iterations and %llu ms",
           (unsigned long long)hs_loop_iterations(rt.loop),
           (unsigned long long)(hs_clock_monotonic_msec() - rt.started_msec));

    if (rt.svc && hs_state_is_failed(&rt.svc->rt)) {
        hs_log(HS_LOG_NOTICE, "service %s ended failed", rt.svc->name);
        rc = 1;
    }
    if (rt.sup)
        hs_supervisor_free(rt.sup);
    if (rt.signal_fd >= 0)
        (void)close(rt.signal_fd);
    hs_loop_destroy(rt.loop);
    return rc == 0 ? 0 : 1;
}
