/*
 * User= and Group=: resolution only. Applying them needs a child between fork
 * and exec, and a test process that drops privileges cannot come back -- the
 * integration test covers the fork side, and it runs as root.
 */
#include "helmsman/compat.h"
#include "helmsman/cred.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void resolve_nothing(void)
{
    struct hs_cred cred;
    char err[128];

    HS_EQ_I64(hs_cred_resolve(NULL, NULL, &cred, err, sizeof(err)), 0);
    HS_CHECK(!cred.drop_user);
    HS_CHECK(!cred.drop_group);
    /* An empty value is "unset", the same way the loader treats it. */
    HS_EQ_I64(hs_cred_resolve("", "", &cred, err, sizeof(err)), 0);
    HS_CHECK(!cred.drop_user);
    HS_CHECK(!cred.drop_group);
}

static void resolve_the_running_user(void)
{
    struct passwd *pw = getpwuid(getuid());
    struct hs_cred cred;
    char err[128];

    HS_REQUIRE(pw != NULL);
    HS_REQUIRE(pw->pw_name != NULL);
    HS_EQ_I64(hs_cred_resolve(pw->pw_name, NULL, &cred, err, sizeof(err)), 0);
    HS_CHECK(cred.drop_user);
    HS_EQ_U64(cred.uid, pw->pw_uid);
    /* User= alone takes the primary group with it: keeping the manager's gid
     * is how a service stays half root. */
    HS_CHECK(cred.drop_group);
    HS_EQ_U64(cred.gid, pw->pw_gid);
    HS_EQ_STR(cred.name, pw->pw_name);
    HS_EQ_STR(cred.home, pw->pw_dir ? pw->pw_dir : "/");
}

static void resolve_a_numeric_user(void)
{
    struct passwd *pw = getpwuid(getuid());
    struct hs_cred cred;
    char id[32];
    char err[128];

    (void)snprintf(id, sizeof(id), "%u", (unsigned)getuid());
    HS_EQ_I64(hs_cred_resolve(id, NULL, &cred, err, sizeof(err)), 0);
    HS_CHECK(cred.drop_user);
    HS_EQ_U64(cred.uid, getuid());
    /* A uid the passwd database knows gets its name, home and primary group. */
    HS_REQUIRE(pw != NULL && pw->pw_name != NULL);
    HS_EQ_STR(cred.name, pw->pw_name);
    HS_EQ_STR(cred.home, pw->pw_dir ? pw->pw_dir : "/");
}

/* A number with no passwd entry is a bare number. The name must stay empty:
 * initgroups() takes a *name*, and an account somewhere in NSS that happens to
 * be called the same digits is a different account with its own groups. */
static void resolve_a_bare_numeric_user(void)
{
    struct hs_cred cred;
    char id[32];
    char err[128];
    unsigned candidate;
    bool found = false;

    for (candidate = 1000000; candidate < 1000200; candidate++) {
        if (getpwuid((uid_t)candidate) == NULL) {
            found = true;
            break;
        }
    }
    HS_REQUIRE(found);
    (void)snprintf(id, sizeof(id), "%u", candidate);
    HS_EQ_I64(hs_cred_resolve(id, NULL, &cred, err, sizeof(err)), 0);
    HS_CHECK(cred.drop_user);
    HS_EQ_U64(cred.uid, candidate);
    /* The id is the group, the way useradd would have made it. */
    HS_EQ_U64(cred.gid, candidate);
    HS_EQ_STR(cred.name, "");
    /* No entry means no home to read, and "/" is the only answer that is not
     * an invented path. No entry also means no shell to report. */
    HS_EQ_STR(cred.home, "/");
    HS_EQ_STR(cred.shell, "");
}

/*
 * Fault injection. A real NSS backend returning EIO, or one that never fits in
 * 64 KiB, cannot be arranged on four distributions -- but the branch that turns
 * a failed lookup into "no such user" (and then, for a numeric User=, into a
 * bare id with the wrong gid and no groups) is exactly the branch that must
 * never run. So the calls themselves are replaceable.
 */
/* Writable, because struct passwd's fields are char * and -Wcast-qual is on. */
static char injected_name[] = "injected";
static char injected_home[] = "/home/injected";
static char injected_shell[] = "/bin/injected-sh";
/* What the fake passwd entry reports as a shell. A separate pointer so one
 * case can make the entry shell-less ("" is how a service account looks) or
 * absurdly long without rewriting the array the other cases read. */
static char empty_shell[] = "";
static char *fake_shell = injected_shell;

static int fail_with = 0;      /* errno the fake backend returns */
static int fail_calls = 0;     /* how many calls fail, -1 for all */
static int fail_seen = 0;
static int erange_then_hit = 0; /* ERANGE this many times, then a real hit */

static int fake_pw_uid(uid_t id, struct passwd *pw, char *buf, size_t len,
                       struct passwd **hit)
{
    (void)buf;
    (void)len;
    fail_seen++;
    if (erange_then_hit > 0) {
        erange_then_hit--;
        return ERANGE;
    }
    if (fail_calls != 0) {
        if (fail_calls > 0)
            fail_calls--;
        *hit = NULL;
        return fail_with;
    }
    if (id == 4242) {
        *hit = pw;
        pw->pw_uid = id;
        pw->pw_gid = 4343;
        pw->pw_name = injected_name;
        pw->pw_dir = injected_home;
        pw->pw_shell = fake_shell;
        return 0;
    }
    *hit = NULL;
    return 0;
}

static int fake_pw_name(const char *name, struct passwd *pw, char *buf,
                        size_t len, struct passwd **hit)
{
    (void)name;
    (void)buf;
    (void)len;
    if (fail_calls != 0) {
        if (fail_calls > 0)
            fail_calls--;
        *hit = NULL;
        return fail_with;
    }
    *hit = pw;
    pw->pw_uid = 4343;
    pw->pw_gid = 4343;
    pw->pw_name = injected_name;
    pw->pw_dir = injected_home;
    pw->pw_shell = fake_shell;
    return 0;
}

static int fake_gr_name(const char *name, struct group *gr, char *buf,
                        size_t len, struct group **hit)
{
    (void)name;
    (void)buf;
    (void)len;
    if (fail_calls != 0) {
        if (fail_calls > 0)
            fail_calls--;
        *hit = NULL;
        return fail_with;
    }
    *hit = gr;
    gr->gr_gid = 5555;
    return 0;
}

static void inject(int err, int calls)
{
    hs_nss_ops.pw_uid = fake_pw_uid;
    hs_nss_ops.pw_name = fake_pw_name;
    hs_nss_ops.gr_name = fake_gr_name;
    fail_with = err;
    fail_calls = calls;
    fail_seen = 0;
}

static void uninject(void)
{
    hs_nss_ops.pw_uid = getpwuid_r;
    hs_nss_ops.pw_name = getpwnam_r;
    hs_nss_ops.gr_name = getgrnam_r;
    fail_calls = 0;
    erange_then_hit = 0;
}

/* The failure the whole seam exists for: a numeric User= whose lookup failed is
 * not a numeric User= that does not exist. Running as a bare id here would be
 * the manager deciding an identity from an outage. */
static void nss_failure_is_not_absence(void)
{
    struct hs_cred cred;
    char err[128];

    inject(EIO, -1);
    HS_EQ_I64(hs_cred_resolve("1234", NULL, &cred, err, sizeof(err)), -EIO);
    HS_CHECK(strstr(err, "lookup failed") != NULL);
    /* Not the bare-id identity: no gid assumption, no HOME=/. */
    HS_CHECK(!cred.drop_user);

    inject(ENOMEM, -1);
    HS_EQ_I64(hs_cred_resolve("1234", NULL, &cred, err, sizeof(err)),
              -ENOMEM);
    HS_CHECK(!cred.drop_user);

    /* A name is never allowed to degrade either. */
    inject(EIO, -1);
    HS_EQ_I64(hs_cred_resolve("nobody", NULL, &cred, err, sizeof(err)), -EIO);
    HS_CHECK(!cred.drop_user);

    inject(EIO, -1);
    HS_EQ_I64(hs_cred_resolve(NULL, "wheel", &cred, err, sizeof(err)), -EIO);
    HS_CHECK(!cred.drop_group);
    uninject();
}

/* ERANGE is the one answer a bigger buffer fixes; the loop must retry, and the
 * entry it finally reads must be the real one. */
static void erange_grows_and_retries(void)
{
    struct hs_cred cred;
    char err[128];

    inject(0, 0);
    erange_then_hit = 1;
    HS_EQ_I64(hs_cred_resolve("4242", NULL, &cred, err, sizeof(err)), 0);
    HS_CHECK(cred.drop_user);
    HS_EQ_U64(cred.gid, 4343);
    HS_EQ_STR(cred.name, "injected");
    HS_EQ_STR(cred.home, "/home/injected");
    HS_EQ_STR(cred.shell, "/bin/injected-sh");
    /* Two calls: the ERANGE and the retry that fit. */
    HS_EQ_I64(fail_seen, 2);
    uninject();
}

/* A backend that never fits is a failure, not an empty database: 64 KiB of
 * ERANGE used to read as -ENOENT and become a bare id. */
static void erange_forever_is_a_failure(void)
{
    struct hs_cred cred;
    char err[128];

    inject(0, 0);
    erange_then_hit = 1000000;
    HS_EQ_I64(hs_cred_resolve("4242", NULL, &cred, err, sizeof(err)),
              -EOVERFLOW);
    HS_CHECK(strstr(err, "64 KiB") != NULL);
    HS_CHECK(!cred.drop_user);
    uninject();
}

/* SHELL= is the account's shell and nothing else: exported when the entry has
 * one, absent when it does not, and refused rather than cut when it does not
 * fit -- a truncated path starts the wrong program. */
static void shell_rules(void)
{
    struct hs_cred cred;
    char err[128];
    static char long_shell[300];

    inject(0, 0);
    HS_EQ_I64(hs_cred_resolve("injected", NULL, &cred, err, sizeof(err)), 0);
    HS_EQ_STR(cred.shell, "/bin/injected-sh");

    /* A service account with no shell: the entry says nothing, and nothing is
     * what gets exported -- no /bin/sh invented on its behalf. */
    fake_shell = empty_shell;
    HS_EQ_I64(hs_cred_resolve("injected", NULL, &cred, err, sizeof(err)), 0);
    HS_EQ_STR(cred.shell, "");

    (void)memset(long_shell, 'x', sizeof(long_shell) - 1);
    long_shell[sizeof(long_shell) - 1] = '\0';
    fake_shell = long_shell;
    err[0] = '\0';
    HS_EQ_I64(hs_cred_resolve("injected", NULL, &cred, err, sizeof(err)),
              -ENAMETOOLONG);
    HS_CHECK(strstr(err, "shell") != NULL);

    fake_shell = injected_shell;
    uninject();
}

static void reject_malformed(void)
{
    struct hs_cred cred;
    char err[128];

    HS_EQ_I64(hs_cred_resolve("/root", NULL, &cred, err, sizeof(err)),
              -EINVAL);
    HS_EQ_I64(hs_cred_resolve("root:x", NULL, &cred, err, sizeof(err)),
              -EINVAL);
    HS_EQ_I64(hs_cred_resolve("-nobody", NULL, &cred, err, sizeof(err)),
              -EINVAL);
    HS_EQ_I64(hs_cred_resolve("root", "wheel:1", &cred, err, sizeof(err)),
              -EINVAL);
    HS_CHECK(strstr(err, "group") != NULL);
}

static void reject_unknown(void)
{
    struct hs_cred cred;
    char err[128];

    err[0] = '\0';
    HS_EQ_I64(hs_cred_resolve("hs-no-such-user-2471", NULL, &cred, err,
                              sizeof(err)),
              -ENOENT);
    HS_CHECK(strstr(err, "no such user") != NULL);
    HS_EQ_I64(hs_cred_resolve(NULL, "hs-no-such-group-2471", &cred, err,
                              sizeof(err)),
              -ENOENT);
    HS_CHECK(strstr(err, "no such group") != NULL);
}

static void resolve_a_group_alone(void)
{
    struct group *gr = getgrgid(getgid());
    struct hs_cred cred;
    char err[128];

    HS_REQUIRE(gr != NULL);
    HS_REQUIRE(gr->gr_name != NULL);
    HS_EQ_I64(hs_cred_resolve(NULL, gr->gr_name, &cred, err, sizeof(err)), 0);
    HS_CHECK(!cred.drop_user);
    HS_CHECK(cred.drop_group);
    HS_EQ_U64(cred.gid, gr->gr_gid);

    /* And by number, which needs no database at all. */
    {
        char id[32];

        (void)snprintf(id, sizeof(id), "%u", (unsigned)getgid());
        HS_EQ_I64(hs_cred_resolve(NULL, id, &cred, err, sizeof(err)), 0);
        HS_CHECK(cred.drop_group);
        HS_EQ_U64(cred.gid, getgid());
    }
}

/* `User=root` asks to drop to root, which the apply step must treat as "no
 * proof needed": the re-setuid(0) check is only meaningful for a non-root uid,
 * and treating it otherwise made the key fail on its most harmless value. */
static void resolve_root(void)
{
    struct passwd *pw = getpwnam("root");
    struct hs_cred cred;
    char err[128];

    HS_REQUIRE(pw != NULL);
    HS_EQ_I64(hs_cred_resolve("root", NULL, &cred, err, sizeof(err)), 0);
    HS_CHECK(cred.drop_user);
    HS_EQ_U64(cred.uid, 0);
    HS_EQ_U64(cred.gid, pw->pw_gid);
}

/* A Group= that names the user's own group is a no-op the resolver must not
 * mistake for "user only": the caller asked for the group explicitly. */
static void group_named_explicitly(void)
{
    struct passwd *pw = getpwuid(getuid());
    struct hs_cred cred;
    char id[32];
    char err[128];

    HS_REQUIRE(pw != NULL && pw->pw_name != NULL);
    (void)snprintf(id, sizeof(id), "%u", (unsigned)pw->pw_gid);
    HS_EQ_I64(hs_cred_resolve(pw->pw_name, id, &cred, err, sizeof(err)), 0);
    HS_CHECK(cred.drop_user);
    HS_CHECK(cred.drop_group);
    HS_EQ_U64(cred.gid, pw->pw_gid);
}

int main(int argc, char **argv)
{
    const struct hs_test_case cases[] = {
        { "resolve-nothing", resolve_nothing },
        { "resolve-running-user", resolve_the_running_user },
        { "resolve-numeric-user", resolve_a_numeric_user },
        { "resolve-bare-numeric-user", resolve_a_bare_numeric_user },
        { "reject-malformed", reject_malformed },
        { "reject-unknown", reject_unknown },
        { "resolve-group-alone", resolve_a_group_alone },
        { "group-named-explicitly", group_named_explicitly },
        { "resolve-root", resolve_root },
        { "nss-failure-is-not-absence", nss_failure_is_not_absence },
        { "erange-grows-and-retries", erange_grows_and_retries },
        { "erange-forever-is-a-failure", erange_forever_is_a_failure },
        { "shell-rules", shell_rules },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
