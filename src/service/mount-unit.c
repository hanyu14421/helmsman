/*
 * A .mount unit at the supervisor's level: one call to start, one to stop, and
 * the state change that follows each.
 *
 * It lives beside supervise.c rather than inside it because the supervisor is
 * the state machine, not the place where each kind of unit explains its own
 * body. The call itself (and the reason it failed) is src/mount/unit.c.
 */
#include "supervisor-internal.h"

#include "helmsman/mount.h"

int hs_service_mount_start(struct hs_service *svc)
{
    int rc = hs_mount_unit_start(svc);

    if (rc != 0) {
        /* failed, with the reason already set: mount(2) said no, or the mount
         * point could not be made, and either way there is nothing to adopt. */
        (void)hs_state_apply(&svc->rt, HS_EV_START_ABORTED, NULL);
        hs_service_after_stop(svc);
        return rc;
    }
    (void)hs_state_apply(&svc->rt, HS_EV_STARTED, NULL);
    hs_supervisor_report_state(svc);
    hs_deps_notify(svc->sup);
    hs_supervisor_maybe_quit(svc->sup);
    return 0;
}

int hs_service_mount_stop(struct hs_service *svc)
{
    /* During shutdown the key is not consulted: the machine has to be able to
     * go down even if a unit wrote LazyUnmount=no (DESIGN 11.4). */
    bool detach_ok = svc->sup && svc->sup->shutting_down;

    (void)hs_mount_unit_stop(svc, detach_ok);
    /* Either way the unit is no longer mounted by us, so the state is stopped;
     * a busy umount is recorded in mount_reason, where `status` reads it,
     * rather than invented as a fifth state. */
    (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
    hs_service_after_stop(svc);
    return 0;
}
