#include "helmsman/compat.h"
#include "helmsman/rlimit.h"

#include <errno.h>
#include <stddef.h>

const struct hs_rlimit_slot hs_rlimit_slots[] = {
    { "LimitNOFILE", RLIMIT_NOFILE, offsetof(struct hs_service_config,
                                             limit_nofile) },
    { "LimitNPROC", RLIMIT_NPROC, offsetof(struct hs_service_config,
                                           limit_nproc) },
    { "LimitCORE", RLIMIT_CORE, offsetof(struct hs_service_config,
                                         limit_core) },
    { "LimitAS", RLIMIT_AS, offsetof(struct hs_service_config, limit_as) },
    { "LimitMEMLOCK", RLIMIT_MEMLOCK, offsetof(struct hs_service_config,
                                               limit_memlock) },
    { "LimitSTACK", RLIMIT_STACK, offsetof(struct hs_service_config,
                                           limit_stack) },
};

const size_t hs_rlimit_slot_count =
    sizeof(hs_rlimit_slots) / sizeof(hs_rlimit_slots[0]);

/* GCOVR_EXCL_START */
/* Child only, between fork and exec: the counters exec() discards never see
 * this. The integration test is what proves it. */
int hs_rlimit_apply(const struct hs_service_config *cfg)
{
    size_t i;

    if (!cfg)
        return 0;
    for (i = 0; i < hs_rlimit_slot_count; i++) {
        const struct hs_rlimit_slot *slot = &hs_rlimit_slots[i];
        int64_t value =
            *(const int64_t *)(const void *)((const char *)cfg + slot->offset);
        struct rlimit rl;

        if (value == HS_LIMIT_UNSET)
            continue;
        /* Both limits: a soft limit alone is something the program can raise
         * back at will, which makes the key a suggestion. */
        if (value == HS_LIMIT_INFINITY) {
            rl.rlim_cur = RLIM_INFINITY;
            rl.rlim_max = RLIM_INFINITY;
        } else {
            rl.rlim_cur = (rlim_t)value;
            rl.rlim_max = (rlim_t)value;
        }
        if (setrlimit(slot->resource, &rl) != 0)
            return -1;
    }
    return 0;
}
/* GCOVR_EXCL_STOP */
