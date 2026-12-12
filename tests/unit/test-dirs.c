/*
 * dirs.c from the inside: what a name may be, what happens when the tree is
 * already occupied by something that is not a directory, and the teardown.
 *
 * The integration test proves the behaviour a service can see. These cases
 * exist for the paths a service cannot produce on purpose: bad names, a file
 * where a directory belongs, and the second teardown nobody asked for.
 */
#include "helmsman/clock.h"
#include "helmsman/install.h"
#include "helmsman/unit.h"
#include "helmsman/service.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char root[] = "/tmp/hs-dirs-test-XXXXXX";
static char state_root[] = "/tmp/hs-dirs-state-XXXXXX";
static char cache_root[] = "/tmp/hs-dirs-cache-XXXXXX";
static char logs_root[] = "/tmp/hs-dirs-logs-XXXXXX";

static void base(struct hs_supervisor *sup, struct hs_service *svc)
{
    memset(sup, 0, sizeof *sup);
    memset(svc, 0, sizeof *svc);
    hs_service_config_init(&svc->cfg);
    svc->sup = sup;
    svc->cfg.kind = HS_UNIT_SERVICE;
    svc->cfg.type = HS_SVC_TYPE_SIMPLE;
    (void)snprintf(sup->runtime_dir, sizeof(sup->runtime_dir), "%s", root);
    (void)snprintf(sup->state_dir, sizeof(sup->state_dir), "%s", state_root);
    (void)snprintf(sup->cache_dir, sizeof(sup->cache_dir), "%s", cache_root);
    (void)snprintf(sup->logs_dir, sizeof(sup->logs_dir), "%s", logs_root);
}

static void push(struct hs_strvec *vec, const char *s)
{
    HS_REQUIRE(hs_strvec_push_dup(vec, s) == 0);
}

static const char *env_value(const struct hs_strvec *env, const char *key)
{
    size_t klen = strlen(key);
    size_t i;

    for (i = 0; i < env->len; i++)
        if (strncmp(env->items[i], key, klen) == 0 &&
            env->items[i][klen] == '=')
            return env->items[i] + klen + 1;
    return NULL;
}

/* Cache and logs are made like state and, like state, outlive the stop: the
 * only thing they share with runtime is the way they are named. */
static void test_cache_and_logs(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    char path[512];

    base(&sup, &svc);
    push(&svc.cfg.cache_directory, "app/sub");
    push(&svc.cfg.logs_directory, "app");
    svc.cfg.cache_directory_mode = 0700;
    HS_EQ_I64(hs_dirs_prepare(&sup, &svc), 0);
    (void)snprintf(path, sizeof(path), "%s/app/sub", cache_root);
    {
        struct stat st;

        HS_REQUIRE(stat(path, &st) == 0 && S_ISDIR(st.st_mode));
        HS_EQ_U64(st.st_mode & 0777, 0700);
    }
    (void)snprintf(path, sizeof(path), "%s/app", logs_root);
    {
        struct stat st;

        HS_REQUIRE(stat(path, &st) == 0 && S_ISDIR(st.st_mode));
    }
    (void)snprintf(path, sizeof(path), "%s/app/sub", cache_root);
    HS_EQ_STR(env_value(&svc.cfg.environment, "CACHE_DIRECTORY"), path);
    (void)snprintf(path, sizeof(path), "%s/app", logs_root);
    HS_EQ_STR(env_value(&svc.cfg.environment, "LOGS_DIRECTORY"), path);

    /* Teardown owes nothing to either of them: it only walks runtime. */
    hs_dirs_teardown(&svc);
    HS_REQUIRE(access(path, F_OK) == 0);
    (void)snprintf(path, sizeof(path), "%s/app/sub", cache_root);
    HS_REQUIRE(access(path, F_OK) == 0);
    hs_service_config_free(&svc.cfg);
}

static void test_bad_arguments(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;

    base(&sup, &svc);
    HS_EQ_ERR(hs_dirs_prepare(NULL, &svc), EINVAL);
    HS_EQ_ERR(hs_dirs_prepare(&sup, NULL), EINVAL);
    /* Nothing owed to a unit that never asked. */
    HS_EQ_I64(hs_dirs_prepare(&sup, &svc), 0);
    HS_CHECK(svc.cfg.environment.len == 0);
    /* An empty value expands to no names, and that is not an error either. */
    push(&svc.cfg.runtime_directory, "");
    HS_EQ_I64(hs_dirs_prepare(&sup, &svc), 0);
    HS_CHECK(svc.cfg.environment.len == 0);
    hs_service_config_free(&svc.cfg);
}

static void test_no_process_no_directories(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    char probe[512];

    base(&sup, &svc);
    svc.cfg.type = HS_SVC_TYPE_INTERNAL;
    push(&svc.cfg.runtime_directory, "quiet");
    HS_EQ_I64(hs_dirs_prepare(&sup, &svc), 0);
    (void)snprintf(probe, sizeof(probe), "%s/quiet", root);
    HS_CHECK(access(probe, F_OK) != 0);
    HS_CHECK(svc.cfg.environment.len == 0);
    hs_service_config_free(&svc.cfg);
}

static void test_bad_names(void)
{
    static const char *const bad[] = {
        "../up", "/absolute", "a//b", "a/../b",
        /* "." is the root itself: the teardown walks down from there, so it
         * must never reach the tree. */
        ".", "..", "a/.", "a:", "a:b",
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(bad); i++) {
        struct hs_supervisor sup;
        struct hs_service svc;

        base(&sup, &svc);
        HS_REQUIRE(hs_strvec_push_dup(&svc.cfg.runtime_directory, bad[i]) == 0);
        HS_EQ_I64(hs_dirs_prepare(&sup, &svc), -EINVAL);
        hs_service_config_free(&svc.cfg);
    }
}

/* And the loader itself: the same name is refused at load time, where the
 * diagnostic carries a line number instead of surfacing as a failed start. */
static void test_loader_refuses_the_root(void)
{
    static const char text[] = "[Service]\nType=simple\n"
                               "ExecStart=/bin/true\nRuntimeDirectory=.\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_diag_init(&diags);
    hs_service_config_init(&cfg);
    HS_EQ_ERR(hs_unit_load_kind(text, strlen(text), &cfg, HS_UNIT_SERVICE,
                               &diags),
              EINVAL);
    HS_CHECK(diags.errors >= 1);
    hs_service_config_free(&cfg);
}

/* The belt behind the loader: a caller that did not go through it can still
 * hand us "." -- and the teardown must not treat the root as one of the
 * unit's own trees. */
static void test_teardown_defends_the_root(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    char victim[512];
    char keep[600];

    base(&sup, &svc);
    (void)snprintf(victim, sizeof(victim), "%s/victim", root);
    HS_REQUIRE(mkdir(root, 0755) == 0 || errno == EEXIST);
    (void)mkdir(victim, 0755);
    (void)snprintf(keep, sizeof(keep), "%s/keep", victim);
    {
        FILE *f = fopen(keep, "w");

        HS_REQUIRE(f != NULL);
        (void)fputs("keep\n", f);
        (void)fclose(f);
    }
    push(&svc.cfg.runtime_directory, ".");
    hs_dirs_teardown(&svc);
    HS_CHECK(access(keep, F_OK) == 0);
    HS_CHECK(access(victim, F_OK) == 0);
    hs_service_config_free(&svc.cfg);
    (void)unlink(keep);
    (void)rmdir(victim);
}

static void test_creates_and_names(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    char probe[512];
    char want[768];
    const char *got;

    base(&sup, &svc);
    push(&svc.cfg.runtime_directory, "app cache/app");
    push(&svc.cfg.state_directory, "app");
    HS_EQ_I64(hs_dirs_prepare(&sup, &svc), 0);

    (void)snprintf(probe, sizeof(probe), "%s/app", root);
    HS_CHECK(access(probe, F_OK) == 0);
    (void)snprintf(probe, sizeof(probe), "%s/cache/app", root);
    HS_CHECK(access(probe, F_OK) == 0);
    (void)snprintf(probe, sizeof(probe), "%s/app", state_root);
    HS_CHECK(access(probe, F_OK) == 0);

    (void)snprintf(want, sizeof(want), "%s/app:%s/cache/app", root, root);
    got = env_value(&svc.cfg.environment, "RUNTIME_DIRECTORY");
    HS_NOT_NULL(got);
    HS_EQ_STR(got, want);
    (void)snprintf(want, sizeof(want), "%s/app", state_root);
    got = env_value(&svc.cfg.environment, "STATE_DIRECTORY");
    HS_NOT_NULL(got);
    HS_EQ_STR(got, want);

    /* A second start replaces the entry instead of adding another. */
    {
        size_t before = svc.cfg.environment.len;

        HS_EQ_I64(hs_dirs_prepare(&sup, &svc), 0);
        HS_EQ_U64(svc.cfg.environment.len, before);
    }
    hs_service_config_free(&svc.cfg);
}

static void test_file_in_the_way(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    char probe[512];
    FILE *f;

    base(&sup, &svc);
    push(&svc.cfg.runtime_directory, "blocked");
    (void)snprintf(probe, sizeof(probe), "%s/blocked", root);
    f = fopen(probe, "w");
    HS_REQUIRE(f != NULL);
    (void)fclose(f);
    /* A file with the unit's name is not a directory it can use. */
    HS_EQ_ERR(hs_dirs_prepare(&sup, &svc), ENOTDIR);
    (void)unlink(probe);
    hs_service_config_free(&svc.cfg);
}

static void test_teardown_removes_the_tree(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    char probe[512];
    FILE *f;

    base(&sup, &svc);
    push(&svc.cfg.runtime_directory, "app");
    push(&svc.cfg.state_directory, "app");
    HS_EQ_I64(hs_dirs_prepare(&sup, &svc), 0);

    /* The service leaves a socket behind, and a subdirectory: the teardown
     * removes the tree it created, not just the top directory. */
    (void)snprintf(probe, sizeof(probe), "%s/app/sub", root);
    HS_REQUIRE(mkdir(probe, 0755) == 0);
    (void)snprintf(probe, sizeof(probe), "%s/app/sub/socket", root);
    f = fopen(probe, "w");
    HS_REQUIRE(f != NULL);
    (void)fclose(f);

    hs_dirs_teardown(&svc);
    (void)snprintf(probe, sizeof(probe), "%s/app", root);
    HS_CHECK(access(probe, F_OK) != 0);
    /* State is not ours to remove. */
    (void)snprintf(probe, sizeof(probe), "%s/app", state_root);
    HS_CHECK(access(probe, F_OK) == 0);

    /* Asked twice, it says nothing and does nothing. */
    hs_dirs_teardown(&svc);
    hs_strvec_clear(&svc.cfg.runtime_directory);
    hs_strvec_clear(&svc.cfg.state_directory);
    hs_strvec_clear(&svc.cfg.environment);
}


/* A symlink in the middle of a name is not a level: following it would build
 * the unit's directory on the far side of the root. Creation stops there, and
 * the teardown unlinks the link instead of walking through it. */
static void test_link_in_the_chain(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    char link[512];
    char probe[512];
    char outside[] = "/tmp/hs-dirs-outside-XXXXXX";

    base(&sup, &svc);
    HS_REQUIRE(mkdtemp(outside) != NULL);
    (void)snprintf(link, sizeof(link), "%s/link", root);
    HS_CHECK(symlink(outside, link) == 0);
    push(&svc.cfg.runtime_directory, "link/sub");

    HS_CHECK(hs_dirs_prepare(&sup, &svc) != 0);
    (void)snprintf(probe, sizeof(probe), "%s/sub", outside);
    HS_CHECK(access(probe, F_OK) != 0);

    (void)unlink(link);
    (void)rmdir(outside);
    hs_strvec_clear(&svc.cfg.runtime_directory);
    hs_service_config_free(&svc.cfg);
}

static void test_teardown_does_not_follow(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    char probe[512];
    char outside[] = "/tmp/hs-dirs-outside-XXXXXX";
    FILE *f;

    base(&sup, &svc);
    push(&svc.cfg.runtime_directory, "app");
    HS_EQ_I64(hs_dirs_prepare(&sup, &svc), 0);
    HS_REQUIRE(mkdtemp(outside) != NULL);
    (void)snprintf(probe, sizeof(probe), "%s/valuable", outside);
    f = fopen(probe, "w");
    HS_REQUIRE(f != NULL);
    (void)fclose(f);

    /* The unit replaced its own subdirectory with a link before it stopped. */
    (void)snprintf(probe, sizeof(probe), "%s/app/sub", root);
    HS_CHECK(symlink(outside, probe) == 0);

    hs_dirs_teardown(&svc);
    (void)snprintf(probe, sizeof(probe), "%s/app", root);
    HS_CHECK(access(probe, F_OK) != 0);
    (void)snprintf(probe, sizeof(probe), "%s/valuable", outside);
    HS_CHECK(access(probe, F_OK) == 0);

    (void)unlink(probe);
    (void)rmdir(outside);
    hs_strvec_clear(&svc.cfg.runtime_directory);
    hs_service_config_free(&svc.cfg);
}

static void test_maybe_waits_for_the_cleanup(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    char probe[512];

    base(&sup, &svc);
    push(&svc.cfg.runtime_directory, "app");
    HS_EQ_I64(hs_dirs_prepare(&sup, &svc), 0);
    (void)snprintf(probe, sizeof(probe), "%s/app", root);

    /* Nobody asked for a removal yet. */
    hs_dirs_maybe_teardown(&svc);
    HS_CHECK(access(probe, F_OK) == 0);

    /* The stop is final, but ExecStopPost= is still running. */
    svc.dirs_remove_pending = true;
    svc.stop_post_pid = 4321;
    hs_dirs_maybe_teardown(&svc);
    HS_CHECK(access(probe, F_OK) == 0);
    HS_CHECK(svc.dirs_remove_pending);

    /* It is spent: now the directory may go. */
    svc.stop_post_pid = -1;
    hs_dirs_maybe_teardown(&svc);
    HS_CHECK(access(probe, F_OK) != 0);
    HS_CHECK(!svc.dirs_remove_pending);
    hs_strvec_clear(&svc.cfg.runtime_directory);
    hs_strvec_clear(&svc.cfg.environment);
}

static void test_overrides_a_user_value(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    const char *got;

    base(&sup, &svc);
    push(&svc.cfg.runtime_directory, "app");
    push(&svc.cfg.environment, "RUNTIME_DIRECTORY=/wrong");
    HS_EQ_I64(hs_dirs_prepare(&sup, &svc), 0);
    got = env_value(&svc.cfg.environment, "RUNTIME_DIRECTORY");
    HS_NOT_NULL(got);
    HS_CHECK(strcmp(got, "/wrong") != 0);
    HS_EQ_U64(svc.cfg.environment.len, 1);
    hs_strvec_clear(&svc.cfg.runtime_directory);
    hs_strvec_clear(&svc.cfg.environment);
}

static void test_name_too_long(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    char name[501];

    base(&sup, &svc);
    memset(name, 'a', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    push(&svc.cfg.runtime_directory, name);
    HS_EQ_ERR(hs_dirs_prepare(&sup, &svc), ENAMETOOLONG);
    /* A name the loader would have refused, and one too long to join: the
     * teardown skips both in silence, because there is nothing there. */
    push(&svc.cfg.runtime_directory, "../escape");
    hs_dirs_teardown(&svc);
    hs_service_config_free(&svc.cfg);
}

static void test_deep_tree(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;
    char path[512];
    size_t len;
    unsigned i;

    base(&sup, &svc);
    push(&svc.cfg.runtime_directory, "deep");
    HS_EQ_I64(hs_dirs_prepare(&sup, &svc), 0);
    len = (size_t)snprintf(path, sizeof(path), "%s/deep", root);
    for (i = 0; i < 40; i++) {
        (void)memcpy(path + len, "/d", 3);
        len += 2;
        HS_REQUIRE(mkdir(path, 0755) == 0);
    }
    /* Deeper than the walker goes. It gives up, warns, and leaves the tree:
     * the next start finds it empty and carries on. */
    hs_dirs_teardown(&svc);
    hs_service_config_free(&svc.cfg);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        {"cache-and-logs", test_cache_and_logs},
        {"bad-arguments", test_bad_arguments},
        {"no-process", test_no_process_no_directories},
        {"bad-names", test_bad_names},
    {"teardown-root", test_teardown_defends_the_root},
    {"loader-refuses-dot", test_loader_refuses_the_root},
        {"creates-and-names", test_creates_and_names},
        {"file-in-the-way", test_file_in_the_way},
        {"teardown", test_teardown_removes_the_tree},
        {"link-in-chain", test_link_in_the_chain},
        {"teardown-link", test_teardown_does_not_follow},
        {"maybe-waits", test_maybe_waits_for_the_cleanup},
        {"override", test_overrides_a_user_value},
        {"name-too-long", test_name_too_long},
        {"deep-tree", test_deep_tree},
    };

    if (!mkdtemp(root) || !mkdtemp(state_root) || !mkdtemp(cache_root) ||
        !mkdtemp(logs_root))
        return 1;
    {
        int rc = hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);

        (void)rmdir(cache_root);
        (void)rmdir(logs_root);
        (void)rmdir(root);
        (void)rmdir(state_root);
        return rc;
    }
}
