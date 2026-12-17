/*
 * Taking the whole machine down: the graceful pass and the abrupt one.
 *
 * Kept apart from supervise.c because it is the one operation that is not
 * about a service at all -- it is the manager deciding that there will be no
 * more of them, and every row of it is a rule about that decision.
 */
#include "helmsman/compat.h"
#include "helmsman/helper.h"
#include "helmsman/kill-mode.h"
#include "helmsman/log.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <signal.h>
#include <string.h>

void hs_supervisor_shutdown(struct hs_supervisor *sup)
{
    size_t i;

    if (!sup)
        return;
    sup->shutting_down = true;
    for (i = 0; i < sup->count; i++)
        (void)hs_supervisor_stop(sup, sup->services[i]);
    hs_supervisor_maybe_quit(sup);
}

/*
 * "Stop now" means now: everything that could bring a service back is dropped
 * before the signal goes out, and the state is written into STOPPING first so
 * the reap records a stop instead of a crash.
 *
 * The order is the whole function. A restart timer left armed is not a picture
 * of a machine that is going down -- hs_supervisor_idle() counts it, the loop
 * stays alive waiting for it, and when it fires there is nothing to do but
 * return, so the manager waits forever with every process already dead. The
 * timer goes first for that reason and not for tidiness.
 */
void hs_supervisor_shutdown_force(struct hs_supervisor *sup)
{
    size_t i;

    if (!sup)
        return;
    sup->shutting_down = true;
    for (i = 0; i < sup->count; i++) {
        struct hs_service *svc = sup->services[i];

        hs_supervisor_disarm_restart(svc);
        (void)hs_service_unpark(svc);
        svc->waiting_conflicts = false;
        /* A start queued behind a dependency will never be attempted again;
         * leaving the flag set keeps hs_supervisor_settled() false forever. */
        svc->waiting_deps = false;
        /* Going down is a stop request, not a crash: without the transition
         * the reap would record terminated-by-signal and the machine would
         * report a failed unit on its way to power off. STARTING is included
         * because a service killed halfway up has a child to reap too, and the
         * reap path picks its event from the state it finds. */
        if (svc->rt.state == HS_SVC_STARTING ||
            svc->rt.state == HS_SVC_STARTED) {
            if (hs_state_apply(&svc->rt, HS_EV_STOP, NULL) == 0)
                hs_supervisor_report_state(svc);
        }
        /* A socket unit has no process for the SIGKILL below to reach; its
         * addresses are the thing to let go of. */
        if (svc->cfg.kind == HS_UNIT_SOCKET)
            hs_socket_close(svc);
        /* An RunStop= that is running is part of "not going down": kill the
         * command too, and let its own reap path notice. */
        if (svc->stop_pid > 0)
            (void)kill(svc->stop_pid, SIGKILL);
        /* The same for every other command a unit can own. Each is marked
         * spent before the signal, so its exit cannot restart a chain -- a
         * second RunBefore=, the main process, the next cleanup -- on a
         * unit that is already on its way down. "Stop now" means now. */
        if (svc->pre_pid > 0) {
            svc->pre_abandoned = true;
            svc->pre_done = svc->cfg.exec_start_pre.len;
            (void)kill(svc->pre_pid, SIGKILL);
        }
        if (svc->start_post_pid > 0) {
            svc->start_post_abandoned = true;
            svc->start_post_done = svc->cfg.exec_start_post.len;
            (void)kill(svc->start_post_pid, SIGKILL);
        }
        if (svc->reload_pid > 0) {
            /* A reload command is a child of ours and nothing about the unit
             * depends on it: end it, and let its exit be silent. */
            svc->reload_abandoned = true;
            (void)kill(svc->reload_pid, SIGKILL);
        }
        if (svc->stop_post_pid > 0) {
            svc->stop_post_abandoned = true;
            svc->stop_post_done = svc->cfg.exec_stop_post.len;
            (void)kill(svc->stop_post_pid, SIGKILL);
        }
        /* A kernel call out of process: the one child that can outlive every
         * deadline here, because mount(2) on a broken server never returns.
         * "Stop now" includes it, and the stop it was going to be asked for
         * is not needed -- the machine is going down, and DESIGN 11.4 unmounts
         * from mountinfo. */
        if (svc->mount_helper) {
            (void)hs_helper_kill(svc->mount_helper, SIGKILL);
            svc->mount_stop_pending = false;
        }
        /* The SIGKILL about to go out is ours: the record it produces is a
         * stop, not a crash. Without this the reap sees a SIGKILL nobody
         * admits to sending and files the unit as failed on the way down.
         * KILLED, not ESCALATED: no deadline passed, we decided. A watchdog
         * stop keeps its cause -- the kill is how it was carried out. */
        if (svc->pid > 0 && svc->rt.state == HS_SVC_STOPPING &&
            svc->rt.stop_cause != HS_STOP_CAUSE_WATCHDOG)
            svc->rt.stop_cause = HS_STOP_CAUSE_KILLED;
        if (svc->pid > 0 &&
            hs_service_send_stop_signal(svc, SIGKILL, true) != 0)
            hs_log_errno(HS_LOG_WARN, errno, "service %s: SIGKILL failed",
                         svc->name);
        /* Nothing was ever spawned (queued behind a dependency, or an
         * internal unit): the stop is as done as it will ever get, and no
         * reap is coming to say so. */
        if (svc->pid <= 0 && svc->stop_pid <= 0 &&
            svc->rt.state == HS_SVC_STOPPING) {
            (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
            hs_supervisor_report_state(svc);
        }
    }
    hs_supervisor_maybe_quit(sup);
}

static int set_root(char *dst, size_t cap, const char *src)
{
    if (!src || src[0] == '\0')
        return 0;
    if (strlen(src) >= cap)
        return -EINVAL;
    (void)snprintf(dst, cap, "%s", src);
    return 0;
}

int hs_supervisor_set_directory_roots(struct hs_supervisor *sup,
                                      const char *runtime, const char *state,
                                      const char *cache, const char *logs)
{
    int rc;

    if (!sup)
        return -EINVAL;
    rc = set_root(sup->runtime_dir, sizeof(sup->runtime_dir), runtime);
    if (rc == 0)
        rc = set_root(sup->state_dir, sizeof(sup->state_dir), state);
    if (rc == 0)
        rc = set_root(sup->cache_dir, sizeof(sup->cache_dir), cache);
    if (rc == 0)
        rc = set_root(sup->logs_dir, sizeof(sup->logs_dir), logs);
    return rc;
}

int hs_supervisor_set_notify_dir(struct hs_supervisor *sup, const char *dir)
{
    if (!sup || !dir || dir[0] == '\0')
        return -EINVAL;
    if (strlen(dir) >= sizeof(sup->notify_dir))
        return -EINVAL;
    (void)snprintf(sup->notify_dir, sizeof(sup->notify_dir), "%s", dir);
    return 0;
}
