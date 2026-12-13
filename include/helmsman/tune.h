/*
 * Nice= and OOMScoreAdjust=: properties of the process, set between fork and
 * exec. They sit next to the Limit* family because they share its shape -- a
 * child-only kernel setting that exec() carries across -- and differ from it
 * in one way that matters: the kernel refuses the interesting half of both
 * unless the child still holds a privilege, so both must be applied before the
 * credential drop.
 */
#ifndef HELMSMAN_TUNE_H
#define HELMSMAN_TUNE_H

#include "helmsman/unit.h"

/* Out of reach from a unit file: value parsing stops at +/-1000000, so this
 * cannot collide with a number someone wrote, and it is outside both keys'
 * own ranges as well. */
#define HS_TUNE_UNSET 1000001L

#define HS_NICE_MIN (-20)
#define HS_NICE_MAX 19
#define HS_OOM_MIN (-1000)
#define HS_OOM_MAX 1000

/* Clamp a written value into the range the kernel accepts. Separate from
 * apply() so the arithmetic is testable without a fork. */
int hs_tune_nice(long value);
int hs_tune_oom(long value);

/*
 * Set what the unit named. Child only, after chdir and the limits and before
 * the credential drop. Returns 0, or -1 with errno from setpriority() or the
 * write to /proc/self/oom_score_adj.
 */
int hs_tune_apply(const struct hs_service_config *cfg);

#endif
