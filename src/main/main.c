/*
 * helmsman — PID 1 service manager. M0 skeleton: argument handling, PID 1
 * check, signal plumbing through signalfd, event loop, exit.
 *
 * Everything real (units, supervision, early boot) lands in later milestones;
 * what exists here is the part every later milestone stands on.
 */
#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/control.h"
#include "helmsman/leftover.h"
#include "helmsman/file.h"
#include "helmsman/install.h"
#include "helmsman/log.h"
#include "helmsman/loop.h"
#include "helmsman/shutdown.h"
#include "helmsman/strerror.h"
#include "helmsman/supervise.h"
#include "helmsman/boot.h"
#include "helmsman/unit.h"
#include "helmsman/version.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <sys/signalfd.h>

#define HS_UNIT_ARGS_MAX 32
#define HS_UNIT_DIR_ARGS_MAX 4

struct options {
    enum hs_log_level level;
    bool allow_non_pid1;
    bool once;
    bool early_boot;
    const char *root; /* prefix for early-boot probes; "" or a test tree */
    const char *control_path;
    const char *unit_paths[HS_UNIT_ARGS_MAX];
    size_t unit_count;
    const char *unit_dir_args[HS_UNIT_DIR_ARGS_MAX];
    size_t unit_dir_count;
};

struct runtime {
    struct hs_loop *loop;
    int signal_fd;
    uint64_t started_msec;
    struct hs_supervisor *sup;
    struct hs_control *ctl;
    /* Where SIGHUP looks for units. Empty when the units came from --unit
     * paths: those are a development fixture, not a directory to rescan. */
    struct hs_unit_dirs reload;
    bool reload_set;
};

static void usage(FILE *out)
{
    (void)fprintf(out,
        "usage: helmsman [options]\n"
        "\n"
        "options:\n"
        "  --log-level=err|warn|notice|info|debug  console verbosity (default: info)\n"
        "  --allow-non-pid1                        run outside PID 1 (development only)\n"
        "  --unit=FILE                             load a unit; may repeat (development only)\n"
        "  --unit-dir=DIR                          load every unit in DIR, honouring mask and\n"
        "                                          enable links; may repeat\n"
        "  --once                                  exit once startup has settled\n"
        "  --early-boot                            run the S0..S4 stage machine, then continue\n"
        "  --root=PATH                             treat PATH as / for --early-boot (testing)\n"
        "  --control=PATH                          serve the control socket at PATH\n"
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
        if (strcmp(arg, "--once") == 0) {
            opts->once = true;
            continue;
        }
        if (strcmp(arg, "--early-boot") == 0) {
            opts->early_boot = true;
            continue;
        }
        if (strncmp(arg, "--root=", 7) == 0) {
            opts->root = arg + 7;
            continue;
        }
        if (strncmp(arg, "--control=", 10) == 0) {
            opts->control_path = arg + 10;
            continue;
        }
        if (strncmp(arg, "--unit-dir=", 11) == 0) {
            if (opts->unit_dir_count >= HS_UNIT_DIR_ARGS_MAX) {
                (void)fprintf(stderr, "helmsman: too many --unit-dir options\n");
                return 2;
            }
            opts->unit_dir_args[opts->unit_dir_count++] = arg + 11;
            continue;
        }
        if (strncmp(arg, "--unit=", 7) == 0) {
            if (opts->unit_count >= HS_UNIT_ARGS_MAX) {
                (void)fprintf(stderr, "helmsman: too many --unit options\n");
                return 2;
            }
            opts->unit_paths[opts->unit_count++] = arg + 7;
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
    case SIGHUP: {
        /*
         * SIGHUP is the same reload the control verb does, reachable from a
         * console or a terminal that has no socket: one implementation, two
         * doors. Units given by path have nothing to rescan, so there is
         * nothing to pretend about either.
         */
        char summary[192] = "";

        if (!rt->sup || !rt->reload_set) {
            hs_log(HS_LOG_NOTICE,
                   "received SIGHUP: no unit directories to reload (units were "
                   "given by path)");
            return;
        }
        (void)hs_supervisor_reload_dirs(rt->sup, &rt->reload, summary,
                                        sizeof(summary));
        hs_log(HS_LOG_NOTICE, "received SIGHUP, reloaded: %s", summary);
        return;
    }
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
 * Development mode: load every --unit, resolve dependencies, start the ones
 * marked AutoStart, and exit when nothing is left running. The real manager
 * will scan unit directories instead of taking paths, but the load -> link ->
 * start path below is the same one it will use.
 */
static int load_unit(struct runtime *rt, const char *path)
{
    struct hs_diag_list diags;
    char err[192];
    size_t i;
    int rc;

    if (!rt->sup && hs_supervisor_new(rt->loop, &rt->sup) != 0) {
        hs_log_errno(HS_LOG_ERR, errno, "cannot create supervisor");
        return 1;
    }
    hs_diag_init(&diags);
    rc = hs_supervisor_load_file(rt->sup, path, &diags, err, sizeof(err));
    for (i = 0; i < diags.count; i++) {
        (void)fprintf(stderr, "%s:%u: %s: %s\n", path, diags.items[i].lineno,
                      diags.items[i].severity == HS_DIAG_ERROR ? "error"
                                                               : "warning",
                      diags.items[i].message);
    }
    if (rc != 0) {
        /* No diagnostics means the file never got as far as parsing. */
        hs_log(HS_LOG_ERR, "unit %s rejected: %s", path, err);
        return diags.count == 0 ? 1 : 2;
    }
    return 0;
}

/* Load every unit of every --unit-dir. A directory plays both roles (etc and
 * lib) so one flag is enough: a tree is a tree, and duplicate names are
 * deduplicated by the scanner anyway. */
static void load_unit_dirs(struct runtime *rt, const struct options *opts)
{
    size_t i;

    if (!rt->sup && hs_supervisor_new(rt->loop, &rt->sup) != 0) {
        hs_log_errno(HS_LOG_ERR, errno, "cannot create supervisor");
        return;
    }
    for (i = 0; i < opts->unit_dir_count; i++) {
        struct hs_unit_dirs dirs = { opts->unit_dir_args[i],
                                     opts->unit_dir_args[i] };
        char summary[128] = "";

        (void)hs_supervisor_load_dirs(rt->sup, &dirs, summary, sizeof(summary));
        hs_log(HS_LOG_NOTICE, "units in %s: %s", opts->unit_dir_args[i],
               summary);
        /* SIGHUP rescans the first directory given; more than one is a
         * development convenience and the last one does not own the tree. */
        if (!rt->reload_set) {
            rt->reload.etc = opts->unit_dir_args[i];
            rt->reload.lib = opts->unit_dir_args[i];
            rt->reload_set = true;
        }
    }
}

static int run_units(struct runtime *rt, bool once, bool serve_control)
{
    size_t i;
    size_t n;
    bool started_any = false;
    int worst = 0;

    (void)hs_supervisor_link_deps(rt->sup);
    n = hs_supervisor_service_count(rt->sup);
    for (i = 0; i < n; i++) {
        struct hs_service *svc = hs_supervisor_service_at(rt->sup, i);

        if (!svc || !svc->cfg.auto_start)
            continue;
        started_any = true;
        if (hs_supervisor_start_with_deps(rt->sup, svc) < 0 &&
            hs_state_is_failed(&svc->rt))
            worst = worst ? worst : 1;
    }
    if (!started_any)
        hs_log(HS_LOG_WARN, "no AutoStart service among %zu unit(s)", n);
    if (once) {
        /* "Settled" is checked after every state change, and everything we
         * care about happened before this call, so check it now too. */
        hs_supervisor_set_quit_when_settled(rt->sup, true);
    } else if (!serve_control) {
        /* Without a control socket this is a developer run: stop when the
         * last service stops. With one, "everything stopped" is a legitimate
         * state a client can stop and start again from. */
        hs_supervisor_set_quit_when_idle(rt->sup, true);
    }
    return worst;
}

/*
 * The last thing a bare-metal PID 1 does before its event loop ends: save the
 * seed, flush, let go of every mount, and put / back to read-only. In a
 * container or a development run this is all skipped -- unmounting the host's
 * tree is not "shutting down", it is damaging the machine we are a guest on.
 *
 * Failures are warnings, one line each. A machine that cannot unmount /var
 * still has to stop; refusing to exit because a mount is busy would be the
 * same bug the mount was warning about, only louder.
 */
/* sync(2) is XSI, not POSIX, so it is not declared under the feature level
 * this project builds with. The symbol is in libc on every target we build
 * for, and it is the only call that means "everything, now". */
extern void sync(void);

static void late_shutdown(void)
{
    struct hs_shutdown_report rep = { 0, 0, 0, HS_MOUNT_LEFT_UNKNOWN };
    int rc;

    hs_log(HS_LOG_NOTICE, "shutdown: stopping the machine");

    /*
     * The services are down, so anything still running is a leftover: a
     * daemonised child, a grandchild that outlived its parent, something that
     * never read its unit. They are not known to the supervisor and they are
     * the ones that hold a mount open, so they go before the mount table does.
     * Three seconds to leave on SIGTERM, then SIGKILL -- a machine that will
     * not go down because one process refuses is the worse failure.
     */
    {
        struct hs_leftover_report left;

        rc = hs_leftover_end_rest(3000, 2000, &left);
        if (rc < 0)
            hs_log(HS_LOG_WARN, "shutdown: could not look for leftovers (%s)",
                   strerror(-rc));
        else if (left.found == 0)
            hs_log(HS_LOG_INFO, "shutdown: nothing left running");
        else if (left.refused > 0)
            /* EPERM counted as still running, so the count below is honest
             * about a process this machine cannot reach. */
            hs_log(HS_LOG_WARN,
                   "shutdown: %zu could not be signalled, %zu still running",
                   left.refused, left.survived);
        else if (left.survived > 0)
            hs_log(HS_LOG_WARN, "shutdown: %zu survived SIGKILL", left.survived);
        else
            hs_log(HS_LOG_INFO,
                   "shutdown: ended %zu leftover process(es), %zu needed "
                   "SIGKILL", left.found, left.killed);
    }

    rc = hs_boot_seed_save("");
    if (rc < 0)
        hs_log(HS_LOG_WARN, "shutdown: no seed saved (%s); the next boot "
                            "starts from less entropy", strerror(-rc));
    else
        hs_log(HS_LOG_INFO, "shutdown: seed saved for the next boot");

    /* Everything the services wrote should reach the disk before the mounts
     * that carry it start going away. */
    sync();

    rc = hs_shutdown_unmount_all(&rep);
    if (rc < 0)
        hs_log(HS_LOG_WARN, "shutdown: unmounting stopped early (%s)",
               strerror(-rc));

    /* "We tried and it failed" is not "it is still mounted", and only the
     * second number can be checked. `rep.left` is that check -- mountinfo was
     * read back after the pass, while it could still be read -- so a mount
     * that quietly survived cannot hide behind a count of attempts. */
    if (rep.left == HS_MOUNT_LEFT_UNKNOWN)
        hs_log(HS_LOG_WARN, "shutdown: %zu unmounted, %zu detached late, "
                            "mounts left unknown", rep.unmounted, rep.retried);
    else
        hs_log(rep.left == 0 ? HS_LOG_INFO : HS_LOG_WARN,
               "shutdown: %zu mounted left, %zu unmounted, %zu detached late",
               rep.left, rep.unmounted, rep.retried);

    /* Unconditionally, not only when every mount came down: a read-only root
     * is worth more than an empty mount table. If unmounting stopped early,
     * this is the last thing standing between a halted machine and a dirty
     * filesystem, and skipping it leaves / writable for the whole halt. */
    sync();
    rc = hs_shutdown_root_read_only();
    if (rc < 0)
        hs_log(HS_LOG_WARN, "shutdown: / stays writable (%s)", strerror(-rc));
    else
        hs_log(HS_LOG_INFO, "shutdown: / is read-only again");
    sync();
}

int main(int argc, char **argv)
{
    struct options opts = {
        .level = HS_LOG_INFO,
        .allow_non_pid1 = false,
    };
    struct runtime rt;
    char buf[64];
    bool bare_metal = false;
    /* The early boot finishes before `rt` exists; its verdict has to survive
     * long enough to be handed to the control plane, which is the only thing
     * that asks for it. */
    bool boot_ran = false;
    char boot_failure[16] = "";
    int rc;

    rc = parse_args(argc, argv, &opts);
    if (rc != HS_PARSE_CONTINUE)
        return rc;

    hs_log_set_level(opts.level);

    /*
     * A client that hangs up in the middle of a reply must cost a connection,
     * not the manager. Under PID 1 the kernel already ignores signals with no
     * handler, so this protects development mode -- where SIGPIPE's default
     * action would take down the process that is supposed to outlive it. Forked
     * services are unaffected: child_signals() puts SIGPIPE back to SIG_DFL
     * before exec, and a service that wants to die on a broken pipe still does.
     */
    (void)signal(SIGPIPE, SIG_IGN);

    /* PID 1 first, before anything this process could do to the machine. The
     * check used to sit after the early-boot run, so `helmsman --early-boot`
     * started mounting and only then refused -- a non-PID-1 process has no
     * business reaching mount(2) on the host's tree at all. */
    if (getpid() != 1 && !opts.allow_non_pid1) {
        (void)fprintf(stderr,
                      "helmsman: refusing to run as pid %ld; PID 1 only "
                      "(use --allow-non-pid1 for development)\n",
                      (long)getpid());
        return 1;
    }

    {
        struct hs_virt_probe probe = {
            .root = opts.root ? opts.root : "",
            .am_pid1 = getpid() == 1,
            .container_env = getenv("container"),
        };
        struct hs_virt_info virt;

        hs_virt_detect(&probe, &virt);
        bare_metal = hs_virt_is_bare_metal_manager(&virt);
        hs_log(HS_LOG_INFO, "environment: %s%s%s", hs_virt_name(virt.kind),
               virt.in_chroot ? ", in a chroot" : "",
               virt.in_initrd ? ", in an initrd" : "");

        if (opts.early_boot &&
            !hs_virt_may_mount_root(getpid() == 1, virt.kind != HS_VIRT_NONE,
                                    hs_virt_mount_ns_private(),
                                    opts.root != NULL)) {
            /* A plain process on the host would mount into the host's own
             * tree: /proc, /run, /dev. That is not a test, it is damage. */
            hs_log(HS_LOG_ERR, "refusing --early-boot without PID 1 or a "
                               "private mount namespace; use --root=TREE to "
                               "run the stages against a directory");
            return 1;
        }
        if (opts.early_boot) {
            struct hs_boot boot = {
                .root = opts.root ? opts.root : "",
                .in_container = virt.kind != HS_VIRT_NONE,
            };
            size_t n = 0;
            const struct hs_stage *stages = hs_boot_stages(&n);

            boot_ran = true;
            if (hs_boot_run(&boot, stages, n) != 0) {
                /* A failed stage is not a reason to skip the services: boot
                 * without /proc is broken, but a machine that starts nothing
                 * at all is worse. The failure is recorded and reported. */
                (void)hs_boot_record_failure(&boot);
                (void)snprintf(boot_failure, sizeof(boot_failure), "%s",
                               boot.failure.stage);
                hs_log(HS_LOG_ERR,
                       "boot stopped at %s; starting the services anyway",
                       boot.failure.stage);
            }
        }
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

    if (opts.unit_count > 0) {
        size_t i;

        if (!opts.allow_non_pid1) {
            hs_log(HS_LOG_WARN, "--unit is a development mode; "
                                "add --allow-non-pid1 to use it");
            hs_loop_destroy(rt.loop);
            return 2;
        }
        for (i = 0; i < opts.unit_count; i++) {
            rc = load_unit(&rt, opts.unit_paths[i]);
            if (rc != 0) {
                if (rt.sup)
                    hs_supervisor_free(rt.sup);
                hs_loop_destroy(rt.loop);
                return rc;
            }
        }
        (void)run_units(&rt, opts.once, opts.control_path != NULL);
    }

    if (opts.unit_dir_count > 0) {
        load_unit_dirs(&rt, &opts);
        (void)run_units(&rt, opts.once, opts.control_path != NULL);
    } else if (getpid() == 1 && opts.unit_count == 0) {
        /* The real boot: read the two install directories. A machine with no
         * units at all is not an error, it is an empty one. */
        struct options defaults = { 0 };

        defaults.unit_dir_args[0] = HS_UNIT_DIR_ETC;
        defaults.unit_dir_count = 1;
        /* load_unit_dirs() records the tree for SIGHUP, so the real machine
         * needs nothing extra here. */
        load_unit_dirs(&rt, &defaults);
        (void)run_units(&rt, opts.once, opts.control_path != NULL);
    }

    if (opts.control_path) {
        /* Loaded units are optional here: a manager with nothing loaded yet is
         * exactly the one a client wants to `load` into. */
        if (!rt.sup && hs_supervisor_new(rt.loop, &rt.sup) != 0)
            hs_log_errno(HS_LOG_ERR, errno, "cannot create supervisor");
        rc = rt.sup ? hs_control_open(rt.loop, rt.sup, opts.control_path, &rt.ctl)
                    : -EINVAL;
        if (rc < 0)
            hs_log(HS_LOG_WARN, "control socket %s not available (%s)",
                   opts.control_path, hs_strerror(-rc, buf, sizeof(buf)));
        else {
            if (opts.unit_dir_count > 0)
                hs_control_set_unit_dirs(rt.ctl, opts.unit_dir_args[0],
                                         opts.unit_dir_args[0]);
            hs_control_set_boot_state(rt.ctl, boot_ran,
                                      boot_failure[0] ? boot_failure : NULL);
            hs_log(HS_LOG_NOTICE, "control socket listening on %s",
                   opts.control_path);
        }
    }

    /* --once with nothing to supervise and nobody to serve has nothing to
     * wait for: --early-boot is exactly this shape, and blocking on a loop
     * with no sources would look like a hang. */
    if (opts.once && !rt.sup && !opts.control_path) {
        hs_log(HS_LOG_INFO, "--once with no units: nothing to supervise");
        rc = 0;
    } else {
        rc = hs_loop_run(rt.loop);
    }
    if (rc < 0)
        hs_log_errno(HS_LOG_ERR, -rc, "event loop failed");

    hs_log(HS_LOG_INFO, "exiting after %llu iterations and %llu ms",
           (unsigned long long)hs_loop_iterations(rt.loop),
           (unsigned long long)(hs_clock_monotonic_msec() - rt.started_msec));

    {
        size_t i;

        for (i = 0; i < hs_supervisor_service_count(rt.sup); i++) {
            struct hs_service *svc = hs_supervisor_service_at(rt.sup, i);

            if (svc && hs_state_is_failed(&svc->rt)) {
                hs_log(HS_LOG_NOTICE, "service %s ended failed (%s)", svc->name,
                       hs_stop_reason_name(svc->rt.reason));
                rc = 1;
            }
        }
    }
    if (bare_metal)
        late_shutdown();

    hs_control_close(rt.ctl);
    if (rt.sup)
        hs_supervisor_free(rt.sup);
    if (rt.signal_fd >= 0)
        (void)close(rt.signal_fd);
    hs_loop_destroy(rt.loop);
    return rc == 0 ? 0 : 1;
}
