/*
 * The supervisor: owns the children, feeds the state machine, enforces the
 * restart policy.
 *
 * Invariants:
 *   - A service's pid field is the only place the child is remembered; it is
 *     set only after the exec succeeded and cleared when the child is reaped.
 *     No service ever runs with a pid that is not its own child.
 *   - Every waitpid result is matched to a service. An unmatched child means
 *     something else forked (a service's own children, later, will be adopted
 *     and must not be confused with ours) and is logged, not guessed at.
 *   - Restart timers and deadline timers belong to the service; stopping it
 *     cancels both. A stale timer firing on a stopped service is a bug we test
 *     for, not a race we tolerate.
 */
#ifndef HELMSMAN_SUPERVISE_H
#define HELMSMAN_SUPERVISE_H

#include "helmsman/compat.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/unit.h"

#include <sys/types.h>

#define HS_SUPERVISOR_MAX_SERVICES 32
#define HS_SERVICE_NAME_MAX 64

struct hs_supervisor;

struct hs_service {
    char name[HS_SERVICE_NAME_MAX];
    struct hs_service_config cfg;
    struct hs_svc_runtime rt;
    pid_t pid; /* -1 when nothing is running */
    struct hs_loop_timer *deadline;
    struct hs_loop_timer *restart_timer;
    struct hs_supervisor *sup;
    bool start_pending; /* start requested while stopping */
};

int hs_supervisor_new(struct hs_loop *loop, struct hs_supervisor **out);
void hs_supervisor_free(struct hs_supervisor *sup);

struct hs_service *hs_service_create(struct hs_supervisor *sup, const char *name);
void hs_service_destroy(struct hs_service *svc);

/* Start or stop; returns 0, -EBUSY when the request was queued, or -errno. */
int hs_supervisor_start(struct hs_supervisor *sup, struct hs_service *svc);
int hs_supervisor_stop(struct hs_supervisor *sup, struct hs_service *svc);

/* Stop everything and never restart. */
void hs_supervisor_shutdown(struct hs_supervisor *sup);

/* True when nothing is running and no restart is pending. */
bool hs_supervisor_idle(const struct hs_supervisor *sup);

/* Quit the loop as soon as the supervisor is idle. Used by --unit dev mode. */
void hs_supervisor_set_quit_when_idle(struct hs_supervisor *sup, bool on);

#endif /* HELMSMAN_SUPERVISE_H */
