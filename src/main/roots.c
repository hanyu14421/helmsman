/*
 * The directories the command line named, handed to the supervisor.
 *
 * It lives apart from main.c not for length alone: the four --*-dir= options
 * and --notify-dir= are one idea ("where does the tree live in this run"), and
 * keeping them in one function means a new root is added in one place, not at
 * every supervisor creation site.
 */
#include "helmsman/compat.h"
#include "helmsman/supervise.h"

#include "internal.h"

void hs_main_apply_roots(struct runtime *rt)
{
    if (!rt || !rt->sup)
        return;
    (void)hs_supervisor_set_directory_roots(rt->sup, rt->runtime_dir,
                                           rt->state_dir, rt->cache_dir,
                                           rt->logs_dir);
    if (rt->notify_dir)
        (void)hs_supervisor_set_notify_dir(rt->sup, rt->notify_dir);
}
