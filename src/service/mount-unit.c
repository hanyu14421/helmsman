/*
 * A .mount unit at the supervisor's level: one call to start, one to stop, and
 * the state change that follows each.
 *
 * It lives beside supervise.c rather than inside it because the supervisor is
 * the state machine, not the place where each kind of unit explains its own
 * body. The call itself (and the reason it failed) is src/mount/unit.c.
 *
 * The kernel call runs in a helper child (DESIGN 10.0.3). PID 1 asks and
 * returns -EINPROGRESS; the answer arrives through the SIGCHLD path like every
 * other child's, and only then does the unit move. Both halves are needed: the
 * manager never blocks on mount(2), and a client still gets one answer at the
 * end of it.
 */
#include <errno.h>

#include "helmsman/log.h"

#include "supervisor-internal.h"

#include "helmsman/helper.h"
#include "helmsman/mount.h"

/* The child side. `user` is the unit's config, which the fork copied: the child
 * only reads it, and it must not touch the loop, the service table or a
 * descriptor the parent still owns. */
static int mount_in_child(void *user)
{
    return hs_mount_unit_call(user);
}

static int unmount_in_child(void *user)
{
    const struct hs_service *svc = user;

    /* mount_detach was written before the fork for exactly this reader: the
     * child cannot ask whether the machine is shutting down, only what it was
     * told when it was made. */
    return hs_mount_unit_call_stop(&svc->cfg, svc->mount_detach);
}

static void mount_start_done(void *user, int rc)
{
    struct hs_service *svc = user;
    /* A stop arrived while the kernel was being asked. The unit is already in
     * `stopping`; what that stop wanted was for the mount not to be there
     * after it, so the answer decides nothing on its own (DESIGN 10.5). */
    bool stopping = svc->mount_stop_pending;

    svc->mount_helper = NULL;
    svc->mount_stop_pending = false;
    if (hs_mount_unit_finish(svc, rc) != 0) {
        /* failed, with the reason already set: mount(2) said no, or the mount
         * point could not be made, and either way there is nothing to adopt. */
        if (stopping) {
            /* The stop is satisfied by the refusal: nothing was mounted, so
             * there is nothing to take down. The reason still says why the
             * start failed, which is what `status` should read afterwards. */
            (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
        } else {
            (void)hs_state_apply(&svc->rt, HS_EV_START_ABORTED, NULL);
        }
        hs_service_after_stop(svc);
    } else if (stopping) {
        /* It is mounted and it must not stay that way. The unmount is the next
         * child; if one cannot be made, the stop finishes here on its own. */
        if (hs_service_mount_stop(svc) == -EINPROGRESS) {
            hs_deps_notify(svc->sup);
            hs_supervisor_maybe_quit(svc->sup);
            return; /* mount_stop_done answers whoever is waiting */
        }
    } else {
        (void)hs_state_apply(&svc->rt, HS_EV_STARTED, NULL);
        hs_supervisor_report_state(svc);
    }
    hs_deps_notify(svc->sup);
    hs_supervisor_maybe_quit(svc->sup);
    hs_supervisor_unit_settled(svc);
}

static void mount_stop_done(void *user, int rc)
{
    struct hs_service *svc = user;

    svc->mount_helper = NULL;
    /* A second stop during the unmount asked for the same thing this one is
     * finishing; it is answered here. */
    svc->mount_stop_pending = false;
    (void)hs_mount_unit_finish_stop(svc, rc);
    /* Either way the unit is no longer mounted by us, so the state is stopped;
     * a busy umount is recorded in mount_reason, where `status` reads it,
     * rather than invented as a fifth state. */
    (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
    hs_service_after_stop(svc);
    hs_supervisor_unit_settled(svc);
}

int hs_service_mount_start(struct hs_service *svc)
{
    int rc;

    /* A second start while the first is still in flight joins it: a child is
     * already asking the kernel about this mount point, and a second mount(2)
     * would only race it for the same answer. */
    if (svc->mount_helper)
        return -EINPROGRESS;

    rc = hs_mount_unit_prepare(svc);
    if (rc > 0) {
        (void)hs_state_apply(&svc->rt, HS_EV_STARTED, NULL);
        hs_supervisor_report_state(svc);
        hs_deps_notify(svc->sup);
        hs_supervisor_maybe_quit(svc->sup);
        return 0;
    }
    if (rc < 0) {
        (void)hs_state_apply(&svc->rt, HS_EV_START_ABORTED, NULL);
        hs_service_after_stop(svc);
        return rc;
    }
    rc = hs_helper_spawn(mount_in_child, &svc->cfg, mount_start_done, svc,
                         &svc->mount_helper);
    if (rc != 0) {
        /* No child could be made. Doing the call here would block the loop,
         * which is the thing the helper exists to prevent; a start that cannot
         * be attempted is a start that failed.
         *
         * The reason has to be set here too: `status` prints it, and a unit
         * that failed without one reads `failed ok`, which is the one sentence
         * a reader cannot act on. A boot that starts nine .mount units at once
         * is enough to fill the eight-slot table. */
        svc->mount_reason = HS_MOUNT_NOSPAWN;
        (void)hs_state_apply(&svc->rt, HS_EV_START_ABORTED, NULL);
        hs_service_after_stop(svc);
        return rc;
    }
    return -EINPROGRESS;
}

int hs_service_mount_stop(struct hs_service *svc)
{
    int rc;

    if (svc->mount_helper) {
        /* A kernel call is in flight. This cannot become a second syscall yet,
         * and dropping it is worse: the child may already have made the mount,
         * and `stopping` over a mount nobody takes down never converges. The
         * answer handler picks it up (mount_start_done / mount_stop_done). */
        svc->mount_stop_pending = true;
        return -EINPROGRESS;
    }

    /* During shutdown the key is not consulted: the machine has to be able to
     * go down even if a unit wrote LazyUnmount=no (DESIGN 11.4). */
    svc->mount_detach = svc->sup && svc->sup->shutting_down;

    rc = hs_mount_unit_prepare_stop(svc);
    if (rc != 0) {
        /* Nothing to unmount, or the question could not be asked: the unit was
         * never mounted by this generation either way. */
        (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
        hs_service_after_stop(svc);
        return 0;
    }
    rc = hs_helper_spawn(unmount_in_child, svc, mount_stop_done, svc,
                         &svc->mount_helper);
    if (rc != 0) {
        /* The same resource failure on the way out, and the honest report is
         * `unmounted nospawn`: the state machine has four states and no fifth
         * one for "still mounted but nobody could ask", so the reason carries
         * it -- `ok` here would claim an unmount that did not happen. */
        svc->mount_reason = HS_MOUNT_NOSPAWN;
        (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
        hs_service_after_stop(svc);
        return 0;
    }
    return -EINPROGRESS;
}
