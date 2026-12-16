/*
 * Delegating controllers, without a cgroup2: the line cgroup.subtree_control
 * wants, built from cgroup.controllers, and what survives when the kernel
 * refuses that line as a whole.
 *
 * S5.3 is the one stage whose failure nobody sees until a machine boots with an
 * empty scope, so both halves of the decision are pure here: the write is a
 * callback this test supplies, and the names come in as text.
 */
#include "helmsman/boot.h"

#include "internal.h"
#include "framework/hs_test.h"

#include <errno.h>
#include <string.h>

/* A file that answers each write with whatever the test decided. `lines` keeps
 * what was written, so the retries can be checked one by one. */
struct sink {
    const char *refuse;      /* a line equal to this gets -EINVAL */
    const char *refuse_one;  /* a single controller equal to this is refused */
    char seen[8][64];
    size_t n;
};

static int sink_write(void *user, const char *line)
{
    struct sink *s = user;

    if (s->n < HS_ARRAY_LEN(s->seen)) {
        size_t len = strlen(line);

        if (len >= sizeof(s->seen[0]))
            len = sizeof(s->seen[0]) - 1;
        memcpy(s->seen[s->n], line, len);
        s->seen[s->n][len] = '\0';
    }
    s->n++;
    if (s->refuse && strcmp(line, s->refuse) == 0)
        return -EINVAL;
    if (s->refuse_one && strcmp(line, s->refuse_one) == 0)
        return -EINVAL;
    return 0;
}

static void test_wanted_line(void)
{
    char out[256];
    size_t n;

    n = hs_boot_cg_wanted("cpu memory pids\n", out, sizeof(out), 0);
    out[n] = '\0';
    HS_EQ_U64(n, strlen("+cpu +memory +pids"));
    HS_EQ_STR(out, "+cpu +memory +pids");
}

static void test_wanted_blank(void)
{
    char out[256];
    size_t n;

    /* What the kernel actually writes is one line per controller, sometimes
     * with a trailing space. None of that may become a "+". */
    n = hs_boot_cg_wanted("\n  cpu\n\tmemory \r\n\npids \t\n", out, sizeof(out),
                          0);
    out[n] = '\0';
    HS_EQ_STR(out, "+cpu +memory +pids");

    n = hs_boot_cg_wanted("", out, sizeof(out), 0);
    HS_EQ_U64(n, 0);
    n = hs_boot_cg_wanted(" \n\t\r", out, sizeof(out), 0);
    HS_EQ_U64(n, 0);
}

static void test_wanted_appends(void)
{
    char out[64];
    size_t n;

    /* The caller may already hold a prefix: the separator is the caller's. */
    memcpy(out, "+pids", 5);
    n = hs_boot_cg_wanted("cpu", out, sizeof(out), 5);
    out[n] = '\0';
    HS_EQ_STR(out, "+pids +cpu");
}

static void test_wanted_truncates(void)
{
    char out[16];
    size_t n;

    /* "+cpu" needs 4 characters and the separator; "+memory" does not fit, and
     * a half name would be rejected by the kernel with a worse message. */
    n = hs_boot_cg_wanted("cpu memory", out, 10, 0);
    out[n] = '\0';
    HS_EQ_STR(out, "+cpu");

    n = hs_boot_cg_wanted("cpu", out, 4, 0);
    HS_EQ_U64(n, 0);
}

static void test_delegate_all_take(void)
{
    struct sink s = { .n = 0 };
    char eff[64];
    size_t n;

    n = hs_boot_cg_delegate("+cpu +memory", sink_write, &s, eff, sizeof(eff));
    HS_EQ_U64(n, strlen("+cpu +memory"));
    HS_EQ_STR(eff, "+cpu +memory");
    /* One write, not one per controller. */
    HS_EQ_U64(s.n, 1);
}

static void test_delegate_retries_one_by_one(void)
{
    struct sink s = { .refuse = "+cpu +memory +pids", .refuse_one = "+cpu" };
    char eff[64];
    size_t n;

    n = hs_boot_cg_delegate("+cpu +memory +pids", sink_write, &s, eff,
                            sizeof(eff));
    HS_EQ_STR(eff, "+memory +pids");
    HS_EQ_U64(n, strlen("+memory +pids"));
    /* The batch, then three single attempts. */
    HS_EQ_U64(s.n, 4);
    HS_EQ_STR(s.seen[1], "+cpu");
    HS_EQ_STR(s.seen[2], "+memory");
    HS_EQ_STR(s.seen[3], "+pids");
}

static void test_delegate_all_refused(void)
{
    struct sink s = { .refuse = "+cpu +memory", .refuse_one = "+memory" };
    char eff[64];
    size_t n;

    /* The batch fails, then memory alone fails: cpu still takes, and the line
     * says so instead of looking like the batch's answer. */
    n = hs_boot_cg_delegate("+cpu +memory", sink_write, &s, eff, sizeof(eff));
    HS_EQ_STR(eff, "+cpu");
    HS_EQ_U64(n, strlen("+cpu"));
}

static void test_delegate_nothing_takes(void)
{
    struct sink s = { .n = 0 };
    char eff[8];
    size_t n;

    /* Every write refused: the caller gets 0 and prints "none". */
    s.refuse = "+cpu";
    s.refuse_one = "+cpu";
    n = hs_boot_cg_delegate("+cpu", sink_write, &s, eff, sizeof(eff));
    HS_EQ_U64(n, 0);
    HS_EQ_STR(eff, "");
}

static void test_delegate_bounds(void)
{
    struct sink s = { .n = 0 };
    char eff[8];
    size_t n;

    /* A short buffer keeps the whole controllers that fit and stops: after the
     * batch is refused, "+cpu" fits in 8 bytes and "+memory" does not. */
    s.refuse = "+cpu +memory";
    n = hs_boot_cg_delegate("+cpu +memory", sink_write, &s, eff, sizeof(eff));
    HS_EQ_STR(eff, "+cpu");
    HS_EQ_U64(n, 4);

    /* One line that fits nowhere is reported as nothing rather than as half. */
    s.n = 0;
    HS_EQ_U64(hs_boot_cg_delegate("+cpu", sink_write, &s, eff, 4), 0);

    /* Degenerate inputs are refused before anything is written. */
    s.n = 0;
    HS_EQ_U64(hs_boot_cg_delegate("", sink_write, &s, eff, sizeof(eff)), 0);
    HS_EQ_U64(hs_boot_cg_delegate(NULL, sink_write, &s, eff, sizeof(eff)), 0);
    HS_EQ_U64(hs_boot_cg_delegate("+cpu", NULL, &s, eff, sizeof(eff)), 0);
    HS_EQ_U64(hs_boot_cg_delegate("+cpu", sink_write, &s, NULL, 8), 0);
    HS_EQ_U64(hs_boot_cg_delegate("+cpu", sink_write, &s, eff, 0), 0);
    HS_EQ_U64(s.n, 0);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "wanted-line", test_wanted_line },
        { "wanted-blank", test_wanted_blank },
        { "wanted-appends", test_wanted_appends },
        { "wanted-truncates", test_wanted_truncates },
        { "delegate-all-take", test_delegate_all_take },
        { "delegate-retries", test_delegate_retries_one_by_one },
        { "delegate-all-refused", test_delegate_all_refused },
        { "delegate-nothing-takes", test_delegate_nothing_takes },
        { "delegate-bounds", test_delegate_bounds },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
