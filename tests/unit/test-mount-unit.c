/*
 * A .mount unit's load-time contract: the keys that are required, the name
 * that is not free, and the keys that belong to other kinds.
 *
 * Nothing here mounts anything. The question at load time is whether the unit
 * means one thing; whether the mount succeeds is the runtime layer's answer
 * (tests/unit/test-mount-point.c covers the primitives it is built on).
 */
#include "framework/hs_test.h"

#include "helmsman/install.h"
#include "helmsman/unit.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int load(const char *text, enum hs_unit_kind kind,
                struct hs_service_config *cfg, struct hs_diag_list *diags)
{
    return hs_unit_load_kind(text, strlen(text), cfg, kind, diags);
}

static bool has(const struct hs_diag_list *d, const char *needle)
{
    size_t i;

    for (i = 0; i < d->count; i++) {
        if (strstr(d->items[i].message, needle) != NULL)
            return true;
        if (strstr(d->items[i].hint, needle) != NULL)
            return true;
    }
    return false;
}

/* The unit is refused, and the reason names the key that caused it. */
static void expect_refused(const char *text, enum hs_unit_kind kind,
                           const char *needle)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    (void)load(text, kind, &cfg, &diags);
    HS_CHECK_MSG(diags.errors > 0, "expected a refusal: %s", needle);
    HS_CHECK_MSG(has(&diags, needle), "no diagnostic mentioning: %s", needle);
    hs_service_config_free(&cfg);
}

static void escape_names(void)
{
    char buf[64];

    HS_CHECK(hs_unit_name_escape("/srv/data", buf, sizeof(buf)));
    HS_EQ_STR(buf, "srv-data");
    HS_CHECK(hs_unit_name_escape("/mnt/my data", buf, sizeof(buf)));
    HS_EQ_STR(buf, "mnt-my%20data");
    /* A path of nothing but the root has no name: it would be ".mount". */
    HS_CHECK(!hs_unit_name_escape("/", buf, sizeof(buf)));
    /* A name that only uses plain characters is already its own spelling, so
     * the cgroup leaf name and a mount unit name never disagree. */
    HS_CHECK(hs_unit_name_escape("sshd.service", buf, sizeof(buf)));
    HS_EQ_STR(buf, "sshd.service");
    /* Not enough room is a refusal, not a truncation: a shortened name is a
     * different unit. */
    HS_CHECK(!hs_unit_name_escape("/srv/data", buf, 4));
}

static void mount_minimal(void)
{
    static const char text[] = "[Mount]\nWhat = /dev/sdb1\nWhere = /srv/data\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    char name[HS_UNIT_NAME_MAX];

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(text, HS_UNIT_MOUNT, &cfg, &diags), 0);
    HS_EQ_I64(cfg.kind, HS_UNIT_MOUNT);
    HS_EQ_STR(cfg.mount_what, "/dev/sdb1");
    HS_EQ_STR(cfg.mount_where, "/srv/data");
    /* Type= is optional and its absence is not the empty string: it is "the
     * kernel decides", which is NULL at the mount(2) call site. */
    HS_NULL(cfg.mount_type);
    HS_CHECK(hs_unit_mount_name(&cfg, name, sizeof(name)));
    HS_EQ_STR(name, "srv-data.mount");
    hs_unit_check_mount_name(&cfg, name, &diags);
    HS_EQ_U64(diags.errors, 0);
    hs_service_config_free(&cfg);
}

static void mount_what_is_required(void)
{
    expect_refused("[Mount]\nWhere = /srv/data\n", HS_UNIT_MOUNT,
                   "What= is required");
}


static void mount_where_is_required(void)
{
    expect_refused("[Mount]\nWhat = tmpfs\n", HS_UNIT_MOUNT,
                   "Where= is required");
}


static void mount_where_is_not_normalized(void)
{
    static const char *const bad[] = {
        "Where = /srv//data", "Where = /srv/data/", "Where = /srv/./data",
        "Where = /srv/../data",
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(bad); i++) {
        char text[128];

        /* Refused, and refused loudly: fixing the path up silently would give
         * one mount point two names, and the name is a dependency's input. */
        (void)snprintf(text, sizeof(text), "[Mount]\nWhat = /dev/sdb1\n%s\n",
                       bad[i]);
        expect_refused(text, HS_UNIT_MOUNT, "absolute and already simplified");
    }
}

static void mount_what_is_not_half_a_path(void)
{
    /* A bare name is a filesystem; a path is a path. "srv/data" is neither,
     * and mount(2) would answer ENODEV for a name nobody has. */
    expect_refused("[Mount]\nWhat = srv/data\nWhere = /srv/data\n",
                   HS_UNIT_MOUNT, "not absolute");
    {
        static const char text[] =
            "[Mount]\nWhat = tmpfs\nWhere = /run/scratch\nType = tmpfs\n";
        struct hs_service_config cfg;
        struct hs_diag_list diags;

        hs_service_config_init(&cfg);
        HS_EQ_I64(load(text, HS_UNIT_MOUNT, &cfg, &diags), 0);
        HS_EQ_U64(diags.errors, 0);
        hs_service_config_free(&cfg);
    }
}


static void mount_name_must_match_where(void)
{
    static const char text[] = "[Mount]\nWhat = /dev/sdb1\nWhere = /srv/data\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(text, HS_UNIT_MOUNT, &cfg, &diags), 0);
    HS_EQ_U64(diags.errors, 0);
    /* The right name is accepted... */
    hs_unit_check_mount_name(&cfg, "srv-data.mount", &diags);
    HS_EQ_U64(diags.errors, 0);
    /* ...and a name that is not this path is not: requires= would point at a
     * unit whose file says something else, and nothing would say so. */
    hs_unit_check_mount_name(&cfg, "srv-data2.mount", &diags);
    HS_EQ_U64(diags.errors, 1);
    HS_CHECK(has(&diags, "rename it to srv-data.mount"));
    hs_service_config_free(&cfg);
}

static void swap_is_the_same_kind(void)
{
    static const char text[] = "[Mount]\nWhat = /dev/sda2\nType = swap\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    char name[HS_UNIT_NAME_MAX];

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(text, HS_UNIT_MOUNT, &cfg, &diags), 0);
    HS_EQ_U64(diags.errors, 0);
    HS_CHECK(hs_unit_mount_name(&cfg, name, sizeof(name)));
    HS_EQ_STR(name, "dev-sda2.swap");
    hs_unit_check_mount_name(&cfg, name, &diags);
    HS_EQ_U64(diags.errors, 0);
    hs_service_config_free(&cfg);

    /* A swap area has no mount point. Where= there describes something that
     * never happens, so it is an error rather than a key that is ignored. */
    expect_refused("[Mount]\nWhat = /dev/sda2\nType = swap\n"
                   "Where = /srv/swap\n",
                   HS_UNIT_MOUNT, "a swap unit has no mount point");
    /* swapon(2) takes the area, not the name of a filesystem. */
    expect_refused("[Mount]\nWhat = swap\nType = swap\n", HS_UNIT_MOUNT,
                   "the area itself");
    /* A swap unit has no process either, so the same refusal applies: one
     * rule for both, rather than "Restart= works on a mount but not a swap". */
    expect_refused("[Mount]\nWhat = /dev/sda2\nType = swap\n"
                   "[Service]\nRestart = always\n",
                   HS_UNIT_MOUNT, "[Service] keys belong in a .service unit");
}

static void mount_refuses_service_keys(void)
{
    expect_refused("[Mount]\nWhat = /dev/sdb1\nWhere = /srv/data\n"
                   "[Service]\nExecStart = /bin/true\n",
                   HS_UNIT_MOUNT, "[Service] keys belong in a .service unit");
}


static void service_refuses_mount_keys(void)
{
    expect_refused("[Service]\nExecStart = /bin/true\n"
                   "[Mount]\nWhat = /dev/sdb1\nWhere = /srv/data\n",
                   HS_UNIT_SERVICE, "[Mount] keys belong in a .mount");
}


static void mount_refuses_unknown_keys(void)
{
    /* Automount is not implemented and is not reserved (DESIGN 2, 10.5): a
     * key that promised it would be a rule nobody implements. */
    static const char text[] =
        "[Mount]\nWhat = /dev/sdb1\nWhere = /srv/data\nTimeoutIdleSec = 5s\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_ERR(load(text, HS_UNIT_MOUNT, &cfg, &diags), EINVAL);
    HS_CHECK(has(&diags, "unknown key"));
    hs_service_config_free(&cfg);
}

static void mount_options_carry_no_remount(void)
{
    static const char text[] =
        "[Mount]\nWhat = /dev/sdb1\nWhere = /srv/data\n"
        "Options = rw,remount,noatime\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    /* A warning, not an error: the mount itself is perfectly clear, and
     * reload is where remount belongs. Dropping it silently would be the
     * worse answer -- the file would look like it asked for a remount. */
    HS_EQ_I64(load(text, HS_UNIT_MOUNT, &cfg, &diags), 0);
    HS_EQ_U64(diags.errors, 0);
    HS_EQ_U64(diags.warnings, 1);
    HS_CHECK(has(&diags, "reload is the only way to remount"));
    hs_service_config_free(&cfg);
}

static void mount_device_wait_needs_a_device(void)
{
    static const char text[] =
        "[Mount]\nWhat = tmpfs\nWhere = /run/scratch\nDeviceWait = 5s\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(text, HS_UNIT_MOUNT, &cfg, &diags), 0);
    HS_EQ_U64(diags.errors, 0);
    HS_CHECK(has(&diags, "there is nothing to wait for"));
    hs_service_config_free(&cfg);
}

static void mount_name_from_suffix(void)
{
    HS_EQ_I64(hs_unit_kind_of_name("srv-data.mount"), HS_UNIT_MOUNT);
    HS_EQ_I64(hs_unit_kind_of_name("dev-sda2.swap"), HS_UNIT_MOUNT);
    HS_EQ_I64(hs_unit_kind_of_name("sshd.service"), HS_UNIT_SERVICE);
    /* ".mount" alone is not a name: the suffix needs something in front. */
    HS_EQ_I64(hs_unit_kind_of_name(".mount"), HS_UNIT_SERVICE);
}

static const struct hs_test_case cases[] = {
    { "escape-names", escape_names },
    { "minimal", mount_minimal },
    { "what-required", mount_what_is_required },
    { "where-required", mount_where_is_required },
    { "where-not-normalized", mount_where_is_not_normalized },
    { "what-not-half-a-path", mount_what_is_not_half_a_path },
    { "name-must-match-where", mount_name_must_match_where },
    { "swap-is-a-mount", swap_is_the_same_kind },
    { "refuses-service-keys", mount_refuses_service_keys },
    { "service-refuses-mount-keys", service_refuses_mount_keys },
    { "refuses-unknown-keys", mount_refuses_unknown_keys },
    { "options-no-remount", mount_options_carry_no_remount },
    { "device-wait-needs-device", mount_device_wait_needs_a_device },
    { "kind-from-suffix", mount_name_from_suffix },
};

int main(int argc, char **argv)
{
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
