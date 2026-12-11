/*
 * The last thing PID 1 does: hand the machine over.
 *
 * Everything else in this tree ends with "and then the manager exits", which
 * is fine for a program and fatal for an init: the kernel does not let PID 1
 * go, and an init that returns from main is a panic ("Attempted to kill init!")
 * with the mounts already read-only and nothing left to log it.
 *
 * So the end of the shutdown is a syscall, not a return: sync, then
 * reboot(RB_POWER_OFF | RB_AUTOBOOT | RB_HALT_SYSTEM). In a container the
 * syscall is refused for want of CAP_SYS_BOOT, and there the honest answer is
 * to exit -- that is what ends the container.
 *
 * The syscall and the freeze behind it are function pointers, because the one
 * thing a test machine must not do is power off.
 */
#ifndef HELMSMAN_FINAL_H
#define HELMSMAN_FINAL_H

#include "helmsman/compat.h"

#include <stdbool.h>

enum hs_final_action {
    HS_FINAL_NONE = 0, /* stop the services and leave the machine running */
    HS_FINAL_POWEROFF,
    HS_FINAL_REBOOT,
    HS_FINAL_HALT,
};

/* "poweroff" / "reboot" / "halt", the spelling a client types. */
bool hs_final_parse(const char *text, enum hs_final_action *out);
const char *hs_final_verb(enum hs_final_action action);   /* "poweroff" */
const char *hs_final_gerund(enum hs_final_action action); /* "Powering off." */
/* "power off", for the sentence "would power off": a verb that reads as one. */
const char *hs_final_infinitive(enum hs_final_action action);

/*
 * Offsets from SIGRTMIN, systemd's numbering: +3/+4/+5 are halt/poweroff/
 * reboot through the ordinary stop, +13/+14/+15 the same three without
 * letting a service hold the machine up. Named here so the signal mask in
 * main.c and the decoder in final.c cannot drift apart.
 */
enum hs_rt_offset {
    HS_RT_OFFSET_HALT = 3,
    HS_RT_OFFSET_POWEROFF = 4,
    HS_RT_OFFSET_REBOOT = 5,
    HS_RT_OFFSET_NOW_HALT = 13,
    HS_RT_OFFSET_NOW_POWEROFF = 14,
    HS_RT_OFFSET_NOW_REBOOT = 15,
};

/*
 * The signal-to-verb table, so the numbering has one home and one test. False
 * when the signal is not one of ours; `force` distinguishes "stop and then go
 * down" from "go down now" (SIGRTMIN+13/14/15 vs +3/4/5, systemd's numbering).
 */
bool hs_final_from_signal(int signo, enum hs_final_action *action, bool *force);

/* The reboot(2) command for a verb: RB_POWER_OFF / RB_AUTOBOOT /
 * RB_HALT_SYSTEM. Kept apart from the call so the mapping can be checked
 * without ending the machine the check runs on. */
int hs_final_reboot_cmd(enum hs_final_action action);

/*
 * Who asked for the power state, and which one. "Asked by" is part of the
 * record because a machine that reports only what it is doing cannot explain
 * why it ignored the second request.
 */
struct hs_final_request {
    enum hs_final_action action;
    const char *by;
};

enum hs_final_verdict {
    HS_FINAL_TAKEN = 0,  /* the first request: this is what the machine does */
    HS_FINAL_SAME,       /* the same verb again: nothing changes */
    HS_FINAL_IGNORED,    /* a different verb: the machine is already going */
};

/*
 * The verb is decided once. A shutdown sequence that has already written
 * "Powering off." cannot act on a reboot that arrives afterwards, and a machine
 * that answered both would be lying about one of them. The first request that
 * names a power state owns it; urgency is separate and stays additive (a forced
 * request still forces, because the reason to force does not expire).
 *
 * Pure: no logging, no clock. The caller says what happened to the loser.
 */
enum hs_final_verdict hs_final_latch(struct hs_final_request *req,
                                     enum hs_final_action action,
                                     const char *by);

struct hs_final_ops {
    void (*sync_all)(void *user);
    /* The reboot(2) call. 0 means the machine is going down and this never
     * returns; anything else is -errno. */
    int (*reboot)(enum hs_final_action action, void *user);
    /* Last resort when the syscall is refused on a machine we cannot exit
     * from: block forever with the reason on the console. */
    void (*freeze)(int err, void *user);
};

struct hs_final_report {
    unsigned attempts; /* times the syscall was tried */
    int last_errno;    /* 0 when it never failed */
    bool froze;        /* the freeze hook ran */
    bool exited;       /* a container that was not allowed to reboot */
};

/* How many times the syscall is retried before the freeze. */
#define HS_FINAL_ATTEMPTS 3

/*
 * Do the final action. Returns 0 when there is nothing to do, when the machine
 * went down (only reachable with an injected reboot that returns 0), or when a
 * container was allowed to exit. -EINVAL for a missing op or an action outside
 * the enum; -errno when the machine refused and the freeze hook returned.
 */
int hs_final_run(enum hs_final_action action, const struct hs_final_ops *ops,
                 void *user, bool in_container, struct hs_final_report *out);

/* The real thing: sync(2), reboot(2), and a pause loop that never ends. */
void hs_final_run_rest(enum hs_final_action action, bool in_container);

#endif /* HELMSMAN_FINAL_H */
