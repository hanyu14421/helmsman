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

/* Copy, and refuse to pretend. A truncated user name handed to initgroups()
 * is a *different* user's group list; a truncated HOME is a service running
 * with a directory that does not exist. Both are reported instead. */
static int copy_out(char *dst, size_t cap, const char *src, char *err,
                    size_t errcap, const char *what, const char *value)
{
    if (!src || strlen(src) >= cap) {
        put_err(err, errcap, what, value ? value : "");
        return -ENAMETOOLONG;
    }
    memcpy(dst, src, strlen(src) + 1);
    return 0;
}

/*
 * NSS lookups take a caller buffer and report ERANGE when it was too small.
 * A fixed 4096 is enough for /etc/passwd and not for an LDAP or SSSD entry,
 * and the failure mode of a too-small buffer is a truncation nobody sees. So
 * the buffer starts small and doubles, up to a bound that is a refusal rather
 * than an allocation nobody asked for.
 */
#define NSS_BUF_MAX (64u * 1024u)

static void *nss_grow(void *buf, size_t *cap)
{
    size_t want = *cap ? *cap * 2 : 1024;
    void *grown;

    if (want > NSS_BUF_MAX)
        return NULL;
    grown = realloc(buf, want);
    if (!grown)
        return NULL;
    *cap = want;
    return grown;
}

struct hs_nss_ops hs_nss_ops = {
    .pw_uid = getpwuid_r,
    .pw_name = getpwnam_r,
    .gr_name = getgrnam_r,
};

/* The one place the three answers are separated: "found", "not in the
 * database", and "the database could not be asked". Only the middle one may
 * become a bare numeric identity later on -- an NSS outage that turned into
 * "no such user" would hand the service gid=<uid>, no supplementary groups and
 * HOME=/, all of which are wrong and none of which is visible afterwards. */
static void put_nss_err(char *err, size_t cap, const char *what, int code)
{
    if (err && cap > 0)
        (void)snprintf(err, cap, "%s: %s", what, strerror(code));
}

/* 0 found, -ENOENT no entry, -ENOMEM / -EIO / ... from the backend,
 * -EOVERFLOW when the buffer cap was reached, -ENAMETOOLONG on truncation. */
static int user_by_uid(uid_t id, struct hs_cred *out, char *err, size_t cap)
{
    struct passwd pw;
    struct passwd *hit = NULL;
    char *buf = NULL;
    size_t len = 0;
    int rc = 0;

    for (;;) {
        void *grown = nss_grow(buf, &len);

        if (!grown) {
            free(buf);
            put_err(err, cap, "user lookup needs more than 64 KiB", "");
            return -EOVERFLOW;
        }
        buf = grown;
        hit = NULL;
        rc = hs_nss_ops.pw_uid(id, &pw, buf, len, &hit);
        if (rc != ERANGE)
            break;
    }
    if (rc != 0) {
        free(buf);
        put_nss_err(err, cap, "user lookup failed", rc);
        return -rc;
    }
    if (!hit) {
        free(buf);
        return -ENOENT;
    }
    out->gid = pw.pw_gid;
    rc = copy_out(out->name, sizeof(out->name), pw.pw_name, err, cap,
                  "user name too long", pw.pw_name);
    if (rc == 0)
        rc = copy_out(out->home, sizeof(out->home),
                      pw.pw_dir ? pw.pw_dir : "/", err, cap,
                      "home directory too long", pw.pw_name);
    if (rc == 0 && pw.pw_shell && pw.pw_shell[0])
        rc = copy_out(out->shell, sizeof(out->shell), pw.pw_shell, err, cap,
                      "shell too long", pw.pw_name);
    free(buf);
    return rc;
}

static int user_by_name(const char *user, struct hs_cred *out, char *err,
                        size_t cap)
{
    struct passwd pw;
    struct passwd *hit = NULL;
    char *buf = NULL;
    size_t len = 0;
    int rc = 0;

    for (;;) {
        void *grown = nss_grow(buf, &len);

        if (!grown) {
            free(buf);
            put_err(err, cap, "user lookup needs more than 64 KiB", user);
            return -EOVERFLOW;
        }
        buf = grown;
        hit = NULL;
        rc = hs_nss_ops.pw_name(user, &pw, buf, len, &hit);
        if (rc != ERANGE)
            break;
    }
    if (rc != 0) {
        free(buf);
        put_nss_err(err, cap, "user lookup failed", rc);
        return -rc;
    }
    if (!hit) {
        free(buf);
        return -ENOENT;
    }
    out->uid = pw.pw_uid;
    out->gid = pw.pw_gid;
    rc = copy_out(out->name, sizeof(out->name), pw.pw_name, err, cap,
                  "user name too long", user);
    if (rc == 0)
        rc = copy_out(out->home, sizeof(out->home),
                      pw.pw_dir ? pw.pw_dir : "/", err, cap,
                      "home directory too long", user);
    if (rc == 0 && pw.pw_shell && pw.pw_shell[0])
        rc = copy_out(out->shell, sizeof(out->shell), pw.pw_shell, err, cap,
                      "shell too long", user);
    free(buf);
    return rc;
}

static int find_user(const char *user, struct hs_cred *out, char *err,
                     size_t cap)
{
    unsigned long id;
    int rc;

    if (!plausible(user)) {
        put_err(err, cap, "not a user name or id", user);
        return -EINVAL;
    }
    if (!decimal_id(user, &id)) {
        rc = user_by_name(user, out, err, cap);
        if (rc == -ENOENT)
            put_err(err, cap, "no such user", user);
        out->drop_user = rc == 0;
        return rc;
    }
    if (id > UINT_MAX) {
        put_err(err, cap, "user id out of range", user);
        return -EINVAL;
    }
    out->uid = (uid_t)id;
    rc = user_by_uid((uid_t)id, out, err, cap);
    if (rc == -ENOENT) {
        /* A number with no passwd entry is a bare number: name stays empty so
         * initgroups() is never asked to look it up. A system that happens to
         * have an account *named* "1234" is a different account, and its
         * supplementary groups are not this service's.
         *
         * The group is the id itself, which is the convention useradd follows,
         * and HOME is "/" because there is no entry to read a home from. */
        out->gid = (gid_t)id;
        rc = copy_out(out->home, sizeof(out->home), "/", err, cap,
                      "home directory too long", user);
        if (rc != 0)
            return rc;
    }
    if (rc != 0 && rc != -ENOENT)
        return rc;
    out->drop_user = true;
    return 0;
}

static int find_group(const char *group, struct hs_cred *out, char *err,
                      size_t cap)
{
    struct group gr;
    struct group *hit = NULL;
    char *buf = NULL;
    size_t len = 0;
    unsigned long id;
    int rc = 0;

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
    for (;;) {
        void *grown = nss_grow(buf, &len);

        if (!grown) {
            free(buf);
            put_err(err, cap, "group lookup needs more than 64 KiB", group);
            return -EOVERFLOW;
        }
        buf = grown;
        hit = NULL;
        rc = hs_nss_ops.gr_name(group, &gr, buf, len, &hit);
        if (rc != ERANGE)
            break;
    }
    if (rc != 0) {
        free(buf);
        put_nss_err(err, cap, "group lookup failed", rc);
        return -rc;
    }
    if (!hit) {
        free(buf);
        put_err(err, cap, "no such group", group);
        return -ENOENT;
    }
    out->gid = gr.gr_gid;
    free(buf);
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
        /* An empty name is a numeric id with no passwd entry. There is nothing
         * to look up, so the list is cleared rather than guessed: initgroups()
         * on the *string* of the id would find an account that happens to be
         * named the same digits, and hand this service that account's groups. */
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
