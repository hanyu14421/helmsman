/*
 * Who a service's process is. Two halves, deliberately apart: resolving names
 * happens in the parent, where a failure has a log line and a state to land
 * in; applying them happens between fork and exec, where nothing can be
 * reported except an errno.
 */
#ifndef HELMSMAN_CRED_H
#define HELMSMAN_CRED_H

#include <stdbool.h>
#include <stddef.h>

#include <sys/types.h>

struct hs_cred {
    uid_t uid;
    gid_t gid;
    /* Whether the file named them. `User=root` and "no User=" are the same
     * credentials and not the same request: only the first asks to drop. */
    bool drop_user;
    bool drop_group;
    /* For USER=, LOGNAME= and HOME=, and for initgroups(). Empty when the
     * numeric uid has no passwd entry -- empty is the signal to clear the
     * supplementary groups instead of looking up a name, because the digits of
     * an id are not a user name even when some other account is called that. */
    char name[256]; /* LOGIN_NAME_MAX on glibc and musl alike */
    char home[1024];
};

/*
 * Resolve `User=` and `Group=` (either may be NULL) to credentials. Accepts a
 * name or a decimal id. Returns 0, -ENOENT when the name does not exist, or
 * -EINVAL on a malformed value; `err` (if non-NULL) says which.
 */
int hs_cred_resolve(const char *user, const char *group, struct hs_cred *out,
                    char *err, size_t cap);

/*
 * Become those credentials. Child only, after fork: returns 0 or -1 with
 * errno set. Supplementary groups come from the user's passwd entry; a bare
 * `Group=` clears them, because "run as this group" and "keep root's other
 * groups" cannot both be meant.
 */
int hs_cred_apply(const struct hs_cred *cred);

#endif
