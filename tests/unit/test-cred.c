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
     * an invented path. */
    HS_EQ_STR(cred.home, "/");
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
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
