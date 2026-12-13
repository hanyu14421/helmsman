#include "helmsman/compat.h"
#include "helmsman/cred.h"

#include <errno.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Not in POSIX: glibc declares these in <grp.h> only under _DEFAULT_SOURCE,
 * which the build's strict _POSIX_C_SOURCE turns off. musl declares them
 * unconditionally. Both spellings agree, and both libcs have had them for
 * decades; the declaration here is the portability cost of the strict flag.
 */
extern int setgroups(size_t n, const gid_t *list);
extern int initgroups(const char *user, gid_t group);

/* A name a unit may use: no path, no colon (which would be a uid:gid pair
 * borrowed from another grammar), no leading '-' (which in systemd means
 * "skip the missing user", a rule this project does not have). */
static bool plausible(const char *s)
{
    size_t i;

    if (!s || !s[0] || s[0] == '-')
        return false;
    for (i = 0; s[i]; i++) {
        if (s[i] == '/' || s[i] == ':' || s[i] == ' ' || s[i] == '\t')
            return false;
    }
    return true;
}

static bool decimal_id(const char *s, unsigned long *out)
{
    unsigned long v = 0;
    const char *p;

    if (!s || !s[0])
        return false;
    for (p = s; *p; p++) {
        if (*p < '0' || *p > '9')
            return false;
        if (v > (ULONG_MAX - 9) / 10)
            return false;
        v = v * 10 + (unsigned long)(*p - '0');
    }
    *out = v;
    return true;
}

static void put_err(char *err, size_t cap, const char *what, const char *name)
{
    if (err && cap > 0)
        (void)snprintf(err, cap, "%s: %s", what, name);
}

static int find_user(const char *user, struct hs_cred *out, char *err,
                     size_t cap)
{
    struct passwd pw;
    struct passwd *hit = NULL;
    char buf[4096];
    unsigned long id;

    if (!plausible(user)) {
        put_err(err, cap, "not a user name or id", user);
        return -EINVAL;
    }
    if (decimal_id(user, &id)) {
        if (id > UINT_MAX) {
            put_err(err, cap, "user id out of range", user);
            return -EINVAL;
        }
        /* A uid with an entry still gets its name, home and primary group;
         * one without is a bare number, and the environment says so. */
        if (getpwuid_r((uid_t)id, &pw, buf, sizeof(buf), &hit) != 0)
            hit = NULL;
        out->uid = (uid_t)id;
        if (hit) {
            out->gid = pw.pw_gid;
            (void)snprintf(out->name, sizeof(out->name), "%s", pw.pw_name);
            (void)snprintf(out->home, sizeof(out->home), "%s",
                           pw.pw_dir ? pw.pw_dir : "/");
        } else {
            /* No entry: the id is the group too, which is the convention a
             * useradd account follows anyway. */
            out->gid = (gid_t)id;
            (void)snprintf(out->name, sizeof(out->name), "%s", user);
            (void)snprintf(out->home, sizeof(out->home), "%s", "/");
        }
        out->drop_user = true;
        return 0;
    }
    if (getpwnam_r(user, &pw, buf, sizeof(buf), &hit) != 0 || !hit) {
        put_err(err, cap, "no such user", user);
        return -ENOENT;
    }
    out->uid = pw.pw_uid;
    out->gid = pw.pw_gid;
    (void)snprintf(out->name, sizeof(out->name), "%s", pw.pw_name);
    (void)snprintf(out->home, sizeof(out->home), "%s",
                   pw.pw_dir ? pw.pw_dir : "/");
    out->drop_user = true;
    return 0;
}

static int find_group(const char *group, struct hs_cred *out, char *err,
                      size_t cap)
{
    struct group gr;
    struct group *hit = NULL;
    char buf[4096];
    unsigned long id;

    if (!plausible(group)) {
        put_err(err, cap, "not a group name or id", group);
        return -EINVAL;
    }
    if (decimal_id(group, &id)) {
        /* Unlike a user, a group has nothing else to look up: its id is the
         * whole of what `Group=` means. */
        if (id > UINT_MAX) {
            put_err(err, cap, "group id out of range", group);
            return -EINVAL;
        }
        out->gid = (gid_t)id;
        out->drop_group = true;
        return 0;
    }
    if (getgrnam_r(group, &gr, buf, sizeof(buf), &hit) != 0 || !hit) {
        put_err(err, cap, "no such group", group);
        return -ENOENT;
    }
    out->gid = gr.gr_gid;
    out->drop_group = true;
    return 0;
}

int hs_cred_resolve(const char *user, const char *group, struct hs_cred *out,
                    char *err, size_t cap)
{
    int rc;

    if (!out)
        return -EINVAL;
    (void)memset(out, 0, sizeof(*out));
    if (!user || !user[0]) {
        user = NULL;
        out->drop_user = false;
    }
    if (!group || !group[0]) {
        group = NULL;
        out->drop_group = false;
    }
    if (!user && !group)
        return 0;
    if (user) {
        rc = find_user(user, out, err, cap);
        if (rc != 0)
            return rc;
    }
    if (group) {
        rc = find_group(group, out, err, cap);
        if (rc != 0)
            return rc;
    }
    /* `User=` alone drops to that user's primary group -- systemd's rule and
     * the only safe one: a process that keeps the manager's gid is not the
     * user it claims to be. */
    if (user && !group)
        out->drop_group = true;
    return 0;
}

/* GCOVR_EXCL_START */
/* Runs only in a child between fork and exec, where the counters are a private
 * copy that exec() discards -- the same reason proc.c's child section is
 * excluded. The integration test is what proves it, as root. */
int hs_cred_apply(const struct hs_cred *cred)
{
    if (!cred || (!cred->drop_user && !cred->drop_group))
        return 0;
    /* Order matters and is the classic one: supplementary groups, then the
     * group, then the user, each only while there is still privilege to give
     * away. After setuid() the later calls would fail with EPERM. */
    if (cred->drop_user) {
        if (cred->name[0] ? initgroups(cred->name, cred->gid) != 0
                          : setgroups(0, NULL) != 0)
            return -1;
    } else if (setgroups(0, NULL) != 0) {
        return -1;
    }
    if (setgid(cred->gid) != 0)
        return -1;
    if (cred->drop_user && setuid(cred->uid) != 0)
        return -1;
    /* Prove it: a setuid() that "succeeded" without taking root away (a
     * non-root manager, a saved-set-uid quirk) would run the program as root
     * while the unit says otherwise. */
    if (cred->drop_user && cred->uid != 0 && setuid(0) == 0) {
        errno = EPERM;
        return -1;
    }
    return 0;
}
/* GCOVR_EXCL_STOP */
