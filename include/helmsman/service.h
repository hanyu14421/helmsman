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
    /* What this end said about coming back, read from the raw status by
     * RestartPreventExitStatus= / RestartForceExitStatus=. They live here, on
     * the end, not on the unit: they are a property of one exit and they are
     * answered once. Keeping them on the runtime made a unit remember a
     * verdict about a process that no longer exists. */
    bool prevented;
    bool forced;
};

/* Why a unit is stopping. One answer, kept while it stops, because the exit
 * that ends the stop has to be recorded with it: a watchdog kill and a
 * requested stop produce the same SIGABRT, and only this field can tell them
 * apart. It replaces what used to be three booleans (a watchdog flag, an
 * "overdue" flag and an "escalated" flag) whose combinations nobody could
 * enumerate. Stronger causes survive weaker ones: an escalation does not
 * overwrite the watchdog that caused it. */
enum hs_stop_cause {
    HS_STOP_CAUSE_NONE = 0,   /* not stopping */
    HS_STOP_CAUSE_REQUEST,    /* a stop was asked for */
    HS_STOP_CAUSE_DEPFAILED,  /* a requirement failed */
    HS_STOP_CAUSE_WATCHDOG,   /* the unit stopped answering */
    HS_STOP_CAUSE_ESCALATED,  /* the stop deadline passed; SIGKILL is out */
    /* We sent SIGKILL without a deadline passing: a forced shutdown. The
     * process is just as dead, but calling that a timeout would be a lie the
     * unit never told, and `status` would show a failure that the manager
     * chose. Same field, one more answer. */
    HS_STOP_CAUSE_KILLED,
};

/* Mutable part of a service; the config is separate and never changes. */
/*
 * The intent table (DESIGN 9.1.3): a target, not a state. `NONE` means nobody
 * has asked for anything about this unit yet, which is a different fact from
 * "asked for it to be down".
 */
enum hs_intent {
    HS_INTENT_NONE = 0,
    HS_INTENT_UP,
    HS_INTENT_DOWN,
};

struct hs_svc_runtime {
    enum hs_svc_state state;
    enum hs_stop_reason reason;
    unsigned restarts;       /* consecutive restarts since last clean run */
    enum hs_stop_cause stop_cause;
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
