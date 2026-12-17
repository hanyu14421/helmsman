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

#include <grp.h>
#include <pwd.h>
#include <sys/types.h>

/*
 * The NSS calls the lookups go through, in one struct so a test can make them
 * fail. A real NSS backend that returns EIO is not something a test suite can
 * arrange on four distributions, and the branch that turns "lookup failed" into
 * "atomic identity" is exactly the branch that must never be taken silently.
 */
struct hs_nss_ops {
    int (*pw_uid)(uid_t id, struct passwd *pw, char *buf, size_t len,
                  struct passwd **hit);
    int (*pw_name)(const char *name, struct passwd *pw, char *buf, size_t len,
                   struct passwd **hit);
    int (*gr_name)(const char *name, struct group *gr, char *buf, size_t len,
                   struct group **hit);
};

extern struct hs_nss_ops hs_nss_ops;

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
    /* For SHELL=. Empty when the passwd entry has no shell (a service account
     * often does) or when there is no entry at all; an empty shell is never
     * exported, because inventing /bin/sh would be a guess about the account.
     * Empty therefore means "the program has no SHELL=", not "leave the one
     * the manager was started with": that one is root's. */
    char shell[256];
};

/*
 * Resolve `User=` and `Group=` (either may be NULL) to credentials. Accepts a
 * name or a decimal id. Returns 0, -ENOENT when the name does not exist,
 * -EINVAL on a malformed value, -ENAMETOOLONG when a field does not fit, or
 * the NSS error itself (-EIO, -ENOMEM, -EOVERFLOW) when the lookup failed.
 * "Does not exist" and "could not ask" are different answers: only the first
 * lets a numeric `User=` degrade to a bare id. `err` (if non-NULL) says which.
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
