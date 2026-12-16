/*
 * Service state machine.
 *
 * Four states, as in dinit: stopped, starting, started, stopping. "failed" is
 * not a fifth state — it is derived from the stop reason, because a service
 * that failed and a service that stopped on request are in the same place and
 * differ only in how they got there.
 *
 * Illegal transitions are refused loudly (return -EPERM) instead of being
 * silently folded into "whatever, keep going". A state machine that accepts
 * everything cannot be tested and cannot be trusted.
 */
#ifndef HELMSMAN_SERVICE_H
#define HELMSMAN_SERVICE_H

#include "helmsman/compat.h"
#include "helmsman/unit.h"

enum hs_svc_state {
    HS_SVC_STOPPED = 0,
    HS_SVC_STARTING,
    HS_SVC_STARTED,
    HS_SVC_STOPPING,
};

/* The reasons a service can be stopped, dinit's set plus the watchdog. */
enum hs_stop_reason {
    HS_STOP_NORMAL = 0,      /* exited by itself, exit code 0 */
    HS_STOP_DEPFAILED,       /* a required dependency failed */
    HS_STOP_TERMSIGNAL,      /* killed by a signal it did not ask for */
    HS_STOP_TERMREQUEST,     /* we asked it to stop and it did */
    HS_STOP_EXECFAILED,      /* fork or exec failed */
    /* A start that failed on our side of the process: a directory that could
     * not be made, a socket that could not bind, a mount(2) that refused.
     * Nothing was exec'd, so "exec-failed" would name a step that never
     * happened -- a .mount unit has no exec at all. */
    HS_STOP_STARTFAILED,
    HS_STOP_TIMEDOUT,        /* start or stop deadline passed */
    HS_STOP_SIGNALED,        /* reaped with a nonzero exit status */
    /* WatchdogSec= elapsed without a WATCHDOG=1: the process was ended by us
     * for not answering, which is a failure even though a signal killed it. */
    HS_STOP_WATCHDOG,
    HS_STOP_UNKNOWN,
};

enum hs_svc_event {
    HS_EV_START = 0,        /* start requested */
    HS_EV_STARTED,          /* process is running */
    HS_EV_START_FAILED,     /* fork or exec failed */
    HS_EV_START_ABORTED,    /* the start failed before any process existed */
    HS_EV_EXIT,             /* process ended; payload has the status */
    HS_EV_STOP,             /* stop requested */
    HS_EV_STOPPED,          /* process is gone after a stop request */
    HS_EV_START_TIMEOUT,    /* start deadline passed */
    HS_EV_STOP_TIMEOUT,     /* stop deadline passed; escalate to SIGKILL */
    HS_EV_DEP_FAILED,       /* a required dependency failed */
    HS_EV_WATCHDOG,         /* WatchdogSec= passed with no WATCHDOG=1 */
};

struct hs_svc_status {
    int exit_code;   /* -1 when not an exit */
    int term_signal; /* 0 when not signalled */
};

/* Mutable part of a service; the config is separate and never changes. */
struct hs_svc_runtime {
    enum hs_svc_state state;
    enum hs_stop_reason reason;
    unsigned restarts;       /* consecutive restarts since last clean run */
    bool stop_escalated;     /* SIGKILL already sent for the current stop */
    bool stop_overdue;       /* the stop deadline passed, not just a kill */
    /* The current stop was caused by the watchdog, not by a request: the exit
     * that follows must be recorded as HS_STOP_WATCHDOG even though the
     * status says SIGABRT. */
    bool watchdog_fired;
    /* The end this generation just had is named by RestartPreventExitStatus=:
     * no restart, whatever the policy. Set where the status is read, cleared
     * when the next generation starts. A oneshot that stays up under
     * RemainAfterExit= keeps the flag across the gap with no process behind it;
     * that is harmless, because the only way out of that state is a stop and
     * the restart decision answers NONE for a requested stop before it ever
     * looks at this flag. */
    bool restart_prevented;
    /* The end this generation just had is named by RestartForceExitStatus=:
     * restart even though it looks clean. Same lifetime as the flag above. */
    bool restart_forced;
    struct hs_svc_status last;
};

void hs_svc_runtime_init(struct hs_svc_runtime *rt);

/*
 * Apply one event. Returns 0 when the state changed or the event was a
 * documented no-op, -EPERM when the event is illegal in this state (state is
 * left untouched, the caller logs it).
 */
int hs_state_apply(struct hs_svc_runtime *rt, enum hs_svc_event ev,
                   const struct hs_svc_status *status);

bool hs_state_is_failed(const struct hs_svc_runtime *rt);

/*
 * Clear a failure that was only ever a conclusion about the dependency graph
 * ("a requirement failed"), back to a plain stop. Called when the graph is
 * re-resolved: loading the missing requirement must be able to revive the
 * dependent, and a stale verdict would keep it failed forever.
 * Real failures (exec failed, signalled, timed out) are left alone.
 */
void hs_svc_clear_derived_failure(struct hs_svc_runtime *rt);

enum hs_restart_action {
    HS_RESTART_NONE = 0,
    HS_RESTART_NOW,
    HS_RESTART_GIVE_UP,
};

/* What to do after the service reached STOPPED. */
enum hs_restart_action hs_state_restart_decision(const struct hs_svc_runtime *rt,
                                                 const struct hs_service_config *cfg);

const char *hs_state_name(enum hs_svc_state state);

/*
 * The same four states under the name the unit's kind publishes them by.
 *
 * A .mount unit has no process, so "started" would name the wrong thing twice
 * over: what came up is a file system, and what goes away when it stops is one
 * too. The transition table still moves between the four states -- this is a
 * reading of them, not a second table -- and its words are the contract's
 * (`unmounted -> mounting -> mounted | failed`, DESIGN 10.5).
 */
const char *hs_unit_state_name(enum hs_unit_kind kind, enum hs_svc_state state);
const char *hs_stop_reason_name(enum hs_stop_reason reason);

#endif /* HELMSMAN_SERVICE_H */
