/*
 * The last thing a bare-metal PID 1 does before the machine goes down: end
 * whatever is still running, save the seed, flush, let go of every mount, and
 * put / back to read-only. In a container or a development run none of it
 * runs -- unmounting the host's tree is not "shutting down", it is damaging
 * the machine we are a guest on.
 *
 * Failures are warnings, one line each. A machine that cannot unmount /var
 * still has to stop; refusing to go down because a mount is busy would be the
 * same bug the mount was warning about, only louder.
 *
 * Kept out of main.c because it has nothing to do with arguments or startup:
 * it is the sequence that runs once, at the end, and it is the one place where
 * the machine matters more than the units.
 */
#include "helmsman/compat.h"
#include "helmsman/boot.h"
#include "helmsman/file.h"
#include "helmsman/final.h"
#include "helmsman/leftover.h"
#include "helmsman/log.h"
#include "helmsman/shutdown.h"
#include "helmsman/strerror.h"

#include <errno.h>
#include <string.h>

#include "internal.h"

/* sync(2) is XSI, not POSIX, so it is not declared under the feature level
 * this project builds with. The symbol is in libc on every target we build
 * for, and it is the only call that means "everything, now". */
extern void sync(void);

void hs_main_late_shutdown(void)
{
    struct hs_shutdown_report rep = { 0, 0, 0, HS_MOUNT_LEFT_UNKNOWN };
    int rc;

    hs_log(HS_LOG_NOTICE, "shutdown: stopping the machine");

    /*
     * The services are down, so anything still running is a leftover: a
     * daemonised child, a grandchild that outlived its parent, something that
     * never read its unit. They are not known to the supervisor and they are
     * the ones that hold a mount open, so they go before the mount table does.
     * Three seconds to leave on SIGTERM, then SIGKILL -- a machine that will
     * not go down because one process refuses is the worse failure.
     */
    {
        struct hs_leftover_report left;

        rc = hs_leftover_end_rest(3000, 2000, &left);
        if (rc < 0)
            hs_log(HS_LOG_WARN, "shutdown: could not look for leftovers (%s)",
                   strerror(-rc));
        else if (left.found == 0)
            hs_log(HS_LOG_INFO, "shutdown: nothing left running");
        else if (left.refused > 0)
            /* EPERM counted as still running, so the count below is honest
             * about a process this machine cannot reach. */
            hs_log(HS_LOG_WARN,
                   "shutdown: %zu could not be signalled, %zu still running",
                   left.refused, left.survived);
        else if (left.survived > 0)
            hs_log(HS_LOG_WARN, "shutdown: %zu survived SIGKILL", left.survived);
        else if (left.cg_killed)
            /* The per-process pass did not converge and the subtree was ended
             * in one write: the line says so, because "how" is the only thing
             * that separates a named end from a blunt one. */
            hs_log(HS_LOG_INFO,
                   "shutdown: ended %zu leftover process(es), %zu needed "
                   "SIGKILL, the subtree ended in one write",
                   left.found, left.killed);
        else
            hs_log(HS_LOG_INFO,
                   "shutdown: ended %zu leftover process(es), %zu needed "
                   "SIGKILL", left.found, left.killed);
        /* Named, not swept: these were found after the list was taken, and
         * each one was asked to leave by pid. */
        if (left.swept > 0)
            hs_log(HS_LOG_INFO, "shutdown: %zu swept after the list",
                   left.swept);
        /* The kernel's answer, and the only one that can speak for a process
         * that was forked after the list was taken: `survived` counts the list,
         * this counts the subtree. */
        if (left.scope_populated)
            hs_log(HS_LOG_WARN,
                   "shutdown: the cgroup subtree is still populated");
        /* The other half of "the subtree is the machine": what the scope does
         * not hold was not ended, and saying how much keeps "nothing left
         * running" from being read as "the machine was empty". */
        if (left.outside > 0)
            hs_log(HS_LOG_INFO,
                   "shutdown: %zu process(es) outside the scope, left alone",
                   left.outside);
        if (!left.by_cgroup && left.found > 0)
            hs_log(HS_LOG_INFO, "shutdown: no cgroup scope, the list came from "
                                "/proc");
    }

    rc = hs_boot_seed_save("");
    if (rc < 0)
        hs_log(HS_LOG_WARN, "shutdown: no seed saved (%s); the next boot "
                            "starts from less entropy", strerror(-rc));
    else
        hs_log(HS_LOG_INFO, "shutdown: seed saved for the next boot");

    /* Everything the services wrote should reach the disk before the mounts
     * that carry it start going away. */
    sync();

    rc = hs_shutdown_unmount_all(&rep);
    if (rc < 0)
        hs_log(HS_LOG_WARN, "shutdown: unmounting stopped early (%s)",
               strerror(-rc));

    /* "We tried and it failed" is not "it is still mounted", and only the
     * second number can be checked. `rep.left` is that check -- mountinfo was
     * read back after the pass, while it could still be read -- so a mount
     * that quietly survived cannot hide behind a count of attempts. */
    if (rep.left == HS_MOUNT_LEFT_UNKNOWN)
        hs_log(HS_LOG_WARN, "shutdown: %zu unmounted, %zu detached late, "
                            "mounts left unknown", rep.unmounted, rep.retried);
    else
        hs_log(rep.left == 0 ? HS_LOG_INFO : HS_LOG_WARN,
               "shutdown: %zu mounted left, %zu unmounted, %zu detached late",
               rep.left, rep.unmounted, rep.retried);

    /* Unconditionally, not only when every mount came down: a read-only root
     * is worth more than an empty mount table. If unmounting stopped early,
     * this is the last thing standing between a halted machine and a dirty
     * filesystem, and skipping it leaves / writable for the whole halt. */
    sync();
    rc = hs_shutdown_root_read_only();
    if (rc < 0)
        hs_log(HS_LOG_WARN, "shutdown: / stays writable (%s)", strerror(-rc));
    else
        hs_log(HS_LOG_INFO, "shutdown: / is read-only again");
    sync();
}
