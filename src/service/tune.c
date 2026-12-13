#include "helmsman/compat.h"
#include "helmsman/tune.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#include <sys/resource.h>

int hs_tune_nice(long value)
{
    if (value < HS_NICE_MIN)
        return HS_NICE_MIN;
    if (value > HS_NICE_MAX)
        return HS_NICE_MAX;
    return (int)value;
}

int hs_tune_oom(long value)
{
    if (value < HS_OOM_MIN)
        return HS_OOM_MIN;
    if (value > HS_OOM_MAX)
        return HS_OOM_MAX;
    return (int)value;
}

/* GCOVR_EXCL_START */
/* Child only, between fork and exec: whatever exec() resets never sees this,
 * and the counters the parent's coverage run reads belong to another process.
 * The integration test is what proves these two reached the kernel. */
int hs_tune_apply(const struct hs_service_config *cfg)
{
    if (!cfg)
        return 0;
    /* Real-time and negative values need a privilege the child is about to
     * give away, which is why this runs before hs_cred_apply(). A refusal is
     * a failed start, not a warning: the unit asked for a scheduling
     * position it did not get, and a service that silently runs at nice 0
     * when it said -5 is worse than one that does not start. */
    if (cfg->nice != HS_TUNE_UNSET) {
        if (setpriority(PRIO_PROCESS, 0, hs_tune_nice(cfg->nice)) != 0)
            return -1;
    }
    if (cfg->oom_score_adj != HS_TUNE_UNSET) {
        char buf[16];
        int len =
            snprintf(buf, sizeof(buf), "%d\n", hs_tune_oom(cfg->oom_score_adj));
        int fd;

        if (len <= 0 || (size_t)len >= sizeof(buf)) {
            errno = EINVAL;
            return -1;
        }
        /* Not inherited through exec() the way a limit is; this is the
         * process's own entry, written by the process itself. */
        fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
        if (fd < 0)
            return -1;
        if (write(fd, buf, (size_t)len) != len) {
            int saved = errno;

            (void)close(fd);
            errno = saved ? saved : EIO;
            return -1;
        }
        if (close(fd) != 0)
            return -1;
    }
    return 0;
}
/* GCOVR_EXCL_STOP */
