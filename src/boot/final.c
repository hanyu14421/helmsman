/*
 * The final syscall. See include/helmsman/final.h for why it exists.
 *
 * Order matters and is the same one systemd-shutdown uses: sync once more
 * (the unmounting in late_shutdown() has written things), then the syscall.
 * A container skips the sync: its writes belong to the host's kernel and the
 * host will sync them, while this process is going to exit, not halt a disk.
 */
#include "helmsman/compat.h"
#include "helmsman/final.h"
#include "helmsman/log.h"

#include <errno.h>
#include <string.h>

#include <signal.h>
#include <sys/reboot.h>
#include <unistd.h>

/* sync(2) is XSI, not POSIX: not declared at the feature level this project
 * builds with. Same declaration as main.c, same reason. */
extern void sync(void);

static const struct {
    const char *verb;
    const char *gerund;
    const char *infinitive;
} names[] = {
    { "none", "Stopping.", "stop" },
    { "poweroff", "Powering off.", "power off" },
    { "reboot", "Rebooting.", "reboot" },
    { "halt", "Halting system.", "halt" },
};

static bool in_range(enum hs_final_action action)
{
    return (int)action >= (int)HS_FINAL_NONE &&
           (int)action <= (int)HS_FINAL_HALT;
}

enum hs_final_verdict hs_final_latch(struct hs_final_request *req,
                                     enum hs_final_action action,
                                     const char *by)
{
    if (!req || !in_range(action) || action == HS_FINAL_NONE)
        return HS_FINAL_IGNORED;
    if (req->action == HS_FINAL_NONE) {
        req->action = action;
        req->by = by;
        return HS_FINAL_TAKEN;
    }
    return req->action == action ? HS_FINAL_SAME : HS_FINAL_IGNORED;
}

bool hs_final_parse(const char *text, enum hs_final_action *out)
{
    size_t i;

    if (!text || !out)
        return false;
    for (i = 0; i < HS_ARRAY_LEN(names); i++) {
        if (strcmp(text, names[i].verb) == 0) {
            *out = (enum hs_final_action)i;
            return true;
        }
    }
    return false;
}

const char *hs_final_verb(enum hs_final_action action)
{
    return in_range(action) ? names[action].verb : "?";
}

const char *hs_final_gerund(enum hs_final_action action)
{
    return in_range(action) ? names[action].gerund : "?";
}

const char *hs_final_infinitive(enum hs_final_action action)
{
    return in_range(action) ? names[action].infinitive : "?";
}

bool hs_final_from_signal(int signo, enum hs_final_action *action, bool *force)
{
    int off;

    if (!action || !force || signo < SIGRTMIN || signo > SIGRTMAX)
        return false;
    off = signo - SIGRTMIN;
    *force = off >= HS_RT_OFFSET_NOW_HALT;
    switch (off) {
    case HS_RT_OFFSET_HALT:
        *action = HS_FINAL_HALT;
        return true;
    case HS_RT_OFFSET_POWEROFF:
        *action = HS_FINAL_POWEROFF;
        return true;
    case HS_RT_OFFSET_REBOOT:
        *action = HS_FINAL_REBOOT;
        return true;
    case HS_RT_OFFSET_NOW_HALT:
        *action = HS_FINAL_HALT;
        return true;
    case HS_RT_OFFSET_NOW_POWEROFF:
        *action = HS_FINAL_POWEROFF;
        return true;
    case HS_RT_OFFSET_NOW_REBOOT:
        *action = HS_FINAL_REBOOT;
        return true;
    default:
        return false;
    }
}

int hs_final_reboot_cmd(enum hs_final_action action)
{
    switch (action) {
    case HS_FINAL_REBOOT:
        return RB_AUTOBOOT;
    case HS_FINAL_HALT:
        return RB_HALT_SYSTEM;
    case HS_FINAL_POWEROFF:
    case HS_FINAL_NONE:
    default:
        return RB_POWER_OFF;
    }
}

int hs_final_run(enum hs_final_action action, const struct hs_final_ops *ops,
                 void *user, bool in_container, struct hs_final_report *out)
{
    struct hs_final_report rep = { 0, 0, false, false };
    unsigned attempt;
    int rc = 0;

    if (!ops || !ops->reboot || !ops->freeze || !in_range(action))
        return -EINVAL;
    if (action == HS_FINAL_NONE) {
        if (out)
            *out = rep;
        return 0;
    }

    /* Last chance for the filesystems, and only where a disk will be halted
     * underneath us. */
    if (!in_container && ops->sync_all)
        ops->sync_all(user);

    hs_log(HS_LOG_NOTICE, "shutdown: %s", hs_final_gerund(action));
    for (attempt = 0; attempt < HS_FINAL_ATTEMPTS; attempt++) {
        rep.attempts++;
        rc = ops->reboot(action, user);
        if (rc == 0) {
            /* With the real hook this is unreachable: a successful reboot(2)
             * does not come back. An injected one does, and that is how the
             * test sees "the syscall worked". */
            rep.last_errno = 0;
            if (out)
                *out = rep;
            return 0;
        }
        rep.last_errno = rc;
        if (rc != -EPERM && rc != -EINTR)
            break; /* nothing about trying again would change the answer */
    }

    if (in_container && rep.last_errno == -EPERM) {
        /* No CAP_SYS_BOOT: we cannot end the machine, and exiting is what
         * ends the container. This is a clean stop, not a failure. */
        hs_log(HS_LOG_NOTICE, "shutdown: exiting container");
        rep.exited = true;
        if (out)
            *out = rep;
        return 0;
    }

    hs_log(HS_LOG_ERR,
           "shutdown: the machine refused to go down (%s); freezing rather "
           "than returning from init", strerror(-rep.last_errno));
    rep.froze = true;
    ops->freeze(rep.last_errno, user);
    if (out)
        *out = rep;
    return rep.last_errno;
}

/* ---- the real machine ---------------------------------------------------- */

static void real_sync(void *user)
{
    (void)user;
    sync();
}

static int real_reboot(enum hs_final_action action, void *user)
{
    (void)user;
    if (reboot(hs_final_reboot_cmd(action)) != 0)
        return -errno;
    return 0;
}

static void real_freeze(int err, void *user)
{
    (void)err;
    (void)user;
    /* PID 1 must not leave. Sleeping is the least destructive way to stay. */
    for (;;)
        (void)pause();
}

static const struct hs_final_ops real_ops = {
    real_sync, real_reboot, real_freeze,
};

void hs_final_run_rest(enum hs_final_action action, bool in_container)
{
    (void)hs_final_run(action, &real_ops, NULL, in_container, NULL);
}
