/*
 * The resource limits a unit may set. One table, because six keys that each
 * did their own getrlimit/setrlimit dance would be six places to forget the
 * "both limits" rule.
 */
#ifndef HELMSMAN_RLIMIT_H
#define HELMSMAN_RLIMIT_H

#include <stddef.h>
#include <stdint.h>

#include <sys/resource.h>

#include "helmsman/unit.h"

struct hs_rlimit_slot {
    const char *key;   /* the unit-file spelling, for messages */
    int resource;      /* RLIMIT_* */
    size_t offset;     /* offsetof(struct hs_service_config, ...) */
};

extern const struct hs_rlimit_slot hs_rlimit_slots[];
extern const size_t hs_rlimit_slot_count;

/*
 * Set every limit the unit named, soft and hard. Child only, after chdir and
 * before the credential drop. Returns 0, or -1 with errno set by the failing
 * setrlimit().
 */
int hs_rlimit_apply(const struct hs_service_config *cfg);

#endif
