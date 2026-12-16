/*
 * Events the manager tells subscribers about.
 *
 * This is deliberately a small vocabulary. A control client can call `status`
 * whenever it likes; what it cannot do is notice the moment something changes
 * without polling. So the only thing published here is a state transition --
 * one line per change, the same four states and the same stop reason that
 * `status` prints. Nothing is published for a service that did not change,
 * and nothing about the log: `catlog` already answers that question on demand.
 *
 * The struct carries pointers into the service, so it is only valid for the
 * duration of the publish call. A sink that needs to keep the data must copy.
 */
#ifndef HELMSMAN_EVENT_H
#define HELMSMAN_EVENT_H

#include "helmsman/compat.h"

enum hs_event_kind {
    HS_EVENT_STATE = 0, /* a service changed state */
};

struct hs_event {
    enum hs_event_kind kind;
    const char *unit;
    /* "starting", "started", "stopping", "stopped", or "failed" when the
     * service is stopped for a reason that makes it a failure. */
    const char *state;
    /* Why it stopped; only meaningful when state is "stopped"/"failed". */
    const char *reason;
    /* Whether exit_code and term_signal describe anything: a .mount unit has
     * no process, so its line stops at the reason instead of printing -1 and 0
     * as if they were facts -- the same reason `status` prints no pid for one
     * (DESIGN 10.5). */
    bool has_process;
    int exit_code;
    int term_signal;
};

/*
 * Called from inside the supervisor, between two loop iterations, once per
 * transition. It must not block and must not call back into the supervisor:
 * a subscriber that cannot keep up is the subscriber's problem, not the
 * manager's.
 */
typedef void (*hs_event_publish_fn)(void *user, const struct hs_event *ev);

#endif /* HELMSMAN_EVENT_H */
