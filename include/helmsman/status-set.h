/*
 * A set of wait statuses: exit codes and signals, named by a unit file.
 *
 * `SuccessExitStatus=` and `RestartPreventExitStatus=` are lists of the same
 * two kinds of thing -- a number from 0 to 255, or a signal name -- and both
 * are asked the same question later ("is this status in the set?"). Storing
 * them as bitmaps makes that question a shift, and the set small enough to
 * copy with the rest of the config.
 */
#ifndef HELMSMAN_STATUS_SET_H
#define HELMSMAN_STATUS_SET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct hs_service_config;

/*
 * A signal by the name a unit file uses: `SIGTERM` or `TERM`, `RTMIN+3`, or a
 * bare number 1..64. -1 when the name is none of those.
 */
int hs_signal_by_name(const char *name);

/* "SIGTERM" for a known signal, "signal 37" for one this table does not
 * name: a log line should not print 37 and leave the reader to look it up. */
const char *hs_signal_name(int sig);

struct hs_status_set {
    /* Bit n is set for exit status n, 0..255. */
    unsigned char code[32];
    /* Bit (n - 1) is set for signal n, 1..64. */
    uint64_t signal;
};

/*
 * Parse a whitespace-separated list into `set`, replacing what it held. A
 * number is an exit status; a signal is named with or without the SIG prefix
 * (`SIGSEGV`, `SEGV`, `RTMIN+3`). An empty value empties the set. Returns 0,
 * or -EINVAL with a message in `err` (which may be NULL when the caller only
 * needs the verdict).
 */
int hs_status_set_parse(struct hs_status_set *set, const char *value,
                        char *err, size_t cap);

bool hs_status_set_has_code(const struct hs_status_set *set, int code);
bool hs_status_set_has_signal(const struct hs_status_set *set, int sig);

/*
 * Is this wait status a clean end of the process, as the unit configures it?
 *
 * Clean by default is exit 0 and death by SIGTERM -- the signal a stop sends.
 * `SuccessExitStatus=` adds to that set. Death by a signal other than SIGTERM
 * is not clean even when the exit code it would have had is: the process did
 * not decide to end, something ended it.
 */
bool hs_unit_status_is_clean(const struct hs_service_config *cfg, int status);

/*
 * Is this status named by `SuccessExitStatus=` itself? The difference from
 * `hs_unit_status_is_clean()` is the default: exit 0 and SIGTERM are clean
 * whether or not the file says so, but only a named status may be rewritten
 * to "exited 0" for the rest of the state machine -- SIGTERM has its own
 * meaning there (an exit somebody else caused).
 */
bool hs_unit_status_is_declared_clean(const struct hs_service_config *cfg,
                                      int status);

/*
 * Does `RestartPreventExitStatus=` cover this status? A status in this set is
 * not restarted whatever `Restart=` says, and it is not counted as a failure
 * either -- the unit wanted this end.
 */
bool hs_unit_status_prevents_restart(const struct hs_service_config *cfg,
                                     int status);

/*
 * Does `RestartForceExitStatus=` name this status? Such an end is restarted
 * even though it looks clean: the unit said this one is not a resting place.
 * Asked separately from the policy so the precedence is decided in one place
 * (hs_state_restart_decision): a status in both sets is prevented, not forced.
 */
bool hs_unit_status_forces_restart(const struct hs_service_config *cfg,
                                   int status);

#endif /* HELMSMAN_STATUS_SET_H */
