/*
 * The migration, at its seam.
 *
 * The loader refuses the old keys and names the new one; this function is what
 * `helmsman-check --migrate` calls to write the file that says the new thing.
 * Two properties matter and both are easy to lose: the rewrite must keep the
 * value (a migration that turned a oneshot into a service-with-no-process
 * would be worse than the error it replaces), and it must not touch a key it
 * does not own -- `[Mount] Type=tmpfs` is a filesystem, and renaming it would
 * turn a working fstab unit into nonsense.
 */
#include "helmsman/unit.h"

#include "unit/value.h"

#include "framework/hs_test.h"

#include <string.h>

/* One line in, one line out; NULL when the line is already current. */
static const char *migrate(const char *section, const char *line)
{
    static char buf[256];

    if (!hs_unit_migrate_line(section, line, buf, sizeof(buf)))
        return NULL;
    return buf;
}

static void after_becomes_order_after(void)
{
    HS_EQ_STR(migrate("Unit", "After=a.service b.service"), "Order=after a.service b.service");
    HS_EQ_STR(migrate("Unit", "Before=c.service"), "Order=before c.service");
}

static void the_dependency_words_move(void)
{
    HS_EQ_STR(migrate("Unit", "Requires=a.service"), "Gate=a.service");
    HS_EQ_STR(migrate("Unit", "Wants=b.service"), "Ask=b.service");
    HS_EQ_STR(migrate("Unit", "BindsTo=c.service"), "Bound=c.service");
    HS_EQ_STR(migrate("Unit", "PartOf=d.service"), "Follow=d.service");
    HS_EQ_STR(migrate("Unit", "Depends-ms=e.service"), "Reach=e.service");
    HS_EQ_STR(migrate("Unit", "RequiresMountsFor=/srv/data"), "GatePath=/srv/data");
}

static void type_values_keep_their_meaning(void)
{
    HS_EQ_STR(migrate("Service", "Type=simple"), "Ready=spawn");
    HS_EQ_STR(migrate("Service", "Type=exec"), "Ready=exec");
    HS_EQ_STR(migrate("Service", "Type=notify"), "Ready=notify");
    HS_EQ_STR(migrate("Service", "Type=oneshot"), "Ready=exit");
    HS_EQ_STR(migrate("Service", "Type=forking"), "Ready=pid");
    HS_EQ_STR(migrate("Service", "Type=internal"), "Ready=none");
    /* A value this dialect has never had is carried over unchanged: the loader
     * will refuse it by name, which is better than a silent guess here. */
    HS_EQ_STR(migrate("Service", "Type=dbus"), "Ready=dbus");
}

static void the_run_family_moves(void)
{
    HS_EQ_STR(migrate("Service", "ExecStart=/bin/a"), "Run=/bin/a");
    HS_EQ_STR(migrate("Service", "ExecStartPre=/bin/b"), "RunBefore=/bin/b");
    HS_EQ_STR(migrate("Service", "ExecStartPost=/bin/c"), "RunAfter=/bin/c");
    HS_EQ_STR(migrate("Service", "ExecStop=/bin/d"), "RunStop=/bin/d");
    HS_EQ_STR(migrate("Service", "ExecStopPost=/bin/e"), "RunStopPost=/bin/e");
    HS_EQ_STR(migrate("Service", "ExecReload=/bin/f"), "RunReload=/bin/f");
    HS_EQ_STR(migrate("Service", "RemainAfterExit=yes"), "Stay=yes");
    HS_EQ_STR(migrate("Service", "AutoStart=no"), "AtBoot=no");
}

static void a_mount_type_is_not_a_readiness(void)
{
    /* Same word, different section, different meaning: this is the one line
     * the migration must leave alone even though it says exactly what the keys
     * above say. */
    HS_CHECK(migrate("Mount", "Type=tmpfs") == NULL);
    HS_CHECK(migrate("Mount", "Type=none") == NULL);
}

static void current_spellings_are_left_alone(void)
{
    HS_CHECK(migrate("Unit", "Order=after a.service") == NULL);
    HS_CHECK(migrate("Service", "Ready=spawn") == NULL);
    HS_CHECK(migrate("Service", "Run=/bin/true") == NULL);
    HS_CHECK(migrate("Service", "KillMode=mixed") == NULL);
}

static void lines_that_are_not_keys(void)
{
    /* No '=', a comment, a header, an empty line: the caller prints them. */
    HS_CHECK(migrate("Unit", "just words") == NULL);
    HS_CHECK(migrate("Unit", "# After=a.service") == NULL);
    HS_CHECK(migrate("Unit", "[Service]") == NULL);
    HS_CHECK(migrate("Unit", "") == NULL);
    HS_CHECK(migrate("Unit", "=value") == NULL);
    HS_CHECK(migrate(NULL, "After=a") == NULL);
}

static void the_section_has_to_match(void)
{
    /* A key renamed in the section that owns it, and only there. */
    HS_CHECK(migrate("", "After=a.service") == NULL);
    HS_CHECK(migrate("Install", "Wants=a.service") == NULL);
    HS_EQ_STR(migrate("Unit", "After=a.service"), "Order=after a.service");
}

static void a_short_buffer_is_a_refusal(void)
{
    /* Truncating a unit line silently would produce a file that loads and does
     * something else, so a small buffer is a "no", not a "part". */
    char small[8];
    bool changed = hs_unit_migrate_line("Unit", "After=a-long-unit-name.service",
                                        small, sizeof(small));

    HS_CHECK(!changed);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case tests[] = {
        { "after-becomes-order-after", after_becomes_order_after },
        { "dependency-words", the_dependency_words_move },
        { "type-values", type_values_keep_their_meaning },
        { "run-family", the_run_family_moves },
        { "mount-type-untouched", a_mount_type_is_not_a_readiness },
        { "current-spelling", current_spellings_are_left_alone },
        { "not-a-key", lines_that_are_not_keys },
        { "section", the_section_has_to_match },
        { "short-buffer", a_short_buffer_is_a_refusal },
    };

    return hs_test_run(tests, HS_ARRAY_LEN(tests), argc, argv);
}
