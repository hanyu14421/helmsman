/*
 * The second half of a start: everything from the readiness channel to the
 * fork, and the two ways "up" can be reported afterwards.
 *
 * It lives apart from supervise.c because that file is about the graph and the
 * policy, while this one is about a single fork contract: which descriptors the
 * child gets, what the parent must close, and what a simple service means the
 * moment the fork returns.
 */
#include "helmsman/compat.h"
#include "helmsman/cgroup.h"
#include "helmsman/clock.h"
#include "helmsman/log.h"
#include "helmsman/proc.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <stdio.h>
#include <unistd.h>

/*
 * Spawn the service's own process. Split out of hs_supervisor_start() because
 * ExecStartPre= has to run first and then arrive here: "start" becomes two
 * steps, and the second one is this.
 */
int hs_supervisor_spawn_main(struct hs_service *svc)
{
    struct hs_supervisor *sup = svc->sup;
    int rc;

    /* One scope per generation, made before the fork so the directory exists
     * by the time there is a process to put in it. The previous generation's
     * was released when it stopped, so this is a fresh one and cannot inherit
     * stragglers it would later be blamed for. */
    (void)hs_cgroup_unit_setup(svc);
    /* The readiness channel has to exist before the fork: its path is part of
     * the child's environment, and a service that starts without one would be
     * STARTING forever with nothing to be ready on. */
    hs_timer_notify(svc);
    /* WatchdogSec= is a condition on the readiness channel even for a simple
     * service: the program still has to be able to send WATCHDOG=1, so the
     * socket has to exist whatever the type. */
    if (svc->cfg.type == HS_SVC_TYPE_NOTIFY || svc->cfg.watchdog_ms > 0) {
        rc = hs_notify_open(svc);
        if (rc != 0) {
            hs_log_errno(HS_LOG_ERR, -rc, "service %s: no readiness socket",
                         svc->name);
            (void)hs_state_apply(&svc->rt, HS_EV_START_FAILED, NULL);
            hs_service_after_stop(svc);
            return rc;
        }
    }
    {
        char notify_env[HS_NOTIFY_PATH_MAX + 32];
        const char *extra = NULL;
        int listen[HS_LISTEN_MAX];
        size_t nlisten;
        pid_t pid = -1;
        int capture = -1;
        const char *scope = svc->cg_on ? svc->cg.dir : NULL;

        /* An instance already has its descriptor: the accepted connection.
         * Inheriting the listener too would hand it a second, unrelated
         * object and make it accept connections nobody asked it to serve. */
        nlisten = svc->is_instance
                      ? 0
                      : hs_socket_inherit(sup, svc->name, listen, HS_LISTEN_MAX);
        if (svc->notify_fd >= 0) {
            (void)snprintf(notify_env, sizeof(notify_env), "NOTIFY_SOCKET=%s",
                           svc->notify_path);
            extra = notify_env;
        }
        if (svc->is_instance) {
            rc = hs_proc_spawn_conn(&svc->cfg, svc->name, &sup->env, extra,
                                    svc->conn_fd, &pid, &capture, scope);
        } else {
            rc = hs_proc_spawn_fd(&svc->cfg, svc->name, &sup->env, extra,
                                  listen, nlisten, &pid, &capture, scope);
        }
        /* The child has its own copy now; the manager's end is only a way to
         * start it, and holding it would keep the connection open after the
         * instance is gone. */
        if (svc->conn_fd >= 0) {
            (void)close(svc->conn_fd);
            svc->conn_fd = -1;
        }
        if (rc != 0) {
            hs_notify_close(svc);
            (void)hs_state_apply(&svc->rt, HS_EV_START_FAILED, NULL);
            hs_service_after_stop(svc);
            return rc;
        }
        svc->pid = pid;
        svc->started_ms = hs_clock_monotonic_msec();
        /* Type=forking accepts a pid only if the process behind it began no
         * earlier than this one: the launcher's own start time is the bound,
         * read from the same field the check uses later, so the two numbers
         * are the same clock and no tolerance is needed. Zero means "could
         * not read it", and an unknown never refuses anything. */
        svc->start_ticks = 0;
        (void)hs_proc_start_ticks(pid, &svc->start_ticks);
        if (capture >= 0 && hs_capture_attach(svc, capture) != 0)
            hs_log(HS_LOG_WARN, "service %s: output is not captured", svc->name);
        if (svc->notify_fd >= 0 && hs_notify_watch(svc) != 0)
            hs_log(HS_LOG_WARN, "service %s: readiness channel not watched",
                   svc->name);
    }
    if (svc->cfg.type == HS_SVC_TYPE_SIMPLE ||
        svc->cfg.type == HS_SVC_TYPE_EXEC) {
        (void)hs_state_apply(&svc->rt, HS_EV_STARTED, NULL);
        (void)hs_service_watchdog_arm(svc);
        /* The start is over: the budget that covered ExecStartPre= and the
         * fork has nothing left to wait for. Leaving it armed would put a
         * start clock on a running service -- and its stop, arriving later,
         * would have to displace it. */
        hs_service_deadline_clear(svc);
        /* A simple service is up the moment it is forked, so this is where
         * its start-up commands go. Their failure stops it (start-post.c). */
        if (hs_start_post_begin(svc) < 0)
            hs_start_post_fail(svc, NULL);
    }
    /* forking stays STARTING until the pid file names its daemon: the fork
     * happened, the unit is not up. The launcher's exit is read in reap.c,
     * which is the only place that sees it. */
    /* oneshot stays STARTING until it exits by itself -- and that is the only
     * state a start deadline can catch. */
    /* Already armed while ExecStartPre= ran: the budget covers the whole
     * start, and restarting it here would silently extend it. */
    if (svc->rt.state == HS_SVC_STARTING && svc->cfg.start_timeout_ms > 0 &&
        !svc->deadline)
        hs_service_deadline_start(svc);
    hs_supervisor_report_state(svc);
    hs_deps_notify(sup);
    hs_supervisor_maybe_quit(sup);
    return 0;
}

