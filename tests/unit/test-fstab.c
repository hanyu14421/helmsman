/*
 * fstab, without mounting anything: the parse, the escapes, the collapse of
 * duplicate mount points, the mount order, and the translation of an option
 * string into mount(2) flags and data.
 *
 * These are the decisions S5.5 gets wrong in ways nobody notices until a
 * machine boots with /var mounted over /usr: pure functions, so they are
 * tested here on a machine that is allowed to mount nothing at all.
 */
#include "helmsman/boot.h"
#include "helmsman/mount.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <sys/mount.h>

static void test_parse_basics(void)
{
    static const char text[] = "# a comment\n"
                               "\n"
                               "/dev/sda2 / ext4 defaults 0 1\n"
                               "UUID=1234 /home ext4 rw,noatime 0 2\n";
    struct hs_fstab f;
    const struct hs_fstab_entry *e;

    HS_EQ_I64(hs_fstab_parse(text, &f), 0);
    HS_EQ_U64(f.len, 2);
    HS_EQ_U64(f.skipped, 0);

    e = hs_fstab_find(&f, "/");
    HS_REQUIRE(e != NULL);
    HS_EQ_STR(e->what, "/dev/sda2");
    HS_EQ_STR(e->fstype, "ext4");
    HS_EQ_STR(e->options, "defaults");
    HS_EQ_I64(e->passno, 1);
    HS_CHECK(!e->noauto && !e->nofail && !e->network);

    e = hs_fstab_find(&f, "/home");
    HS_REQUIRE(e != NULL);
    HS_EQ_STR(e->what, "UUID=1234");
    HS_EQ_I64(e->passno, 2);
    hs_fstab_free(&f);
}

static void test_parse_escapes(void)
{
    /* \040 is how fstab spells a space, \011 a tab, \134 a backslash. */
    static const char text[] =
        "LABEL=my\\040disk /mnt/my\\040disk ext4 defaults 0 0\n"
        "//srv/share /mnt/smb cifs user=me,pass=x\\134y 0 0\n";
    struct hs_fstab f;
    const struct hs_fstab_entry *e;

    HS_EQ_I64(hs_fstab_parse(text, &f), 0);
    HS_EQ_U64(f.len, 2);
    e = hs_fstab_find(&f, "/mnt/my disk");
    HS_REQUIRE(e != NULL);
    HS_EQ_STR(e->what, "LABEL=my disk");
    e = hs_fstab_find(&f, "/mnt/smb");
    HS_REQUIRE(e != NULL);
    HS_EQ_STR(e->options, "user=me,pass=x\\y");
    hs_fstab_free(&f);
}

static void test_parse_skips(void)
{
    /* Too few fields, a relative mount point, and a dot component are all
     * "not an entry". Nothing here may become a mount. */
    static const char text[] = "tmpfs /tmp\n"
                               "tmpfs tmp ext4 defaults 0 0\n"
                               "tmpfs /a/./b tmpfs defaults 0 0\n"
                               "tmpfs /a/../b tmpfs defaults 0 0\n"
                               "/dev/sdb1 /data ext4 defaults 0 0\n";
    struct hs_fstab f;

    HS_EQ_I64(hs_fstab_parse(text, &f), 0);
    HS_EQ_U64(f.len, 1);
    HS_EQ_U64(f.skipped, 4);
    HS_CHECK(hs_fstab_find(&f, "/data") != NULL);
    hs_fstab_free(&f);
}

static void test_parse_duplicates(void)
{
    /* Mounting the same point twice nests one filesystem in the other. The
     * last line wins, which is what fstab(5) does for the root. */
    static const char text[] = "/dev/sda1 /srv ext4 ro 0 0\n"
                               "/dev/sdb1 /srv ext4 rw 0 0\n";
    struct hs_fstab f;
    const struct hs_fstab_entry *e;

    HS_EQ_I64(hs_fstab_parse(text, &f), 0);
    HS_EQ_U64(f.len, 1);
    e = hs_fstab_find(&f, "/srv");
    HS_REQUIRE(e != NULL);
    HS_EQ_STR(e->what, "/dev/sdb1");
    HS_EQ_STR(e->options, "rw");
    hs_fstab_free(&f);
}

static void test_parse_network_and_noauto(void)
{
    static const char text[] = "/dev/sdb1 /mnt/usb ext4 noauto,nofail 0 0\n"
                               "srv:/export /mnt/nfs nfs4 defaults 0 0\n"
                               "/dev/sdc1 /mnt/net ext4 _netdev 0 0\n"
                               "/dev/sdd1 /mnt/auto ext4 "
                               "x-systemd.automount,noauto 0 0\n";
    struct hs_fstab f;
    const struct hs_fstab_entry *e;

    HS_EQ_I64(hs_fstab_parse(text, &f), 0);
    HS_EQ_U64(f.len, 4);

    e = hs_fstab_find(&f, "/mnt/usb");
    HS_REQUIRE(e != NULL);
    HS_CHECK(e->noauto && e->nofail && !e->network);

    /* nfs4 is named a network filesystem by its type alone. */
    e = hs_fstab_find(&f, "/mnt/nfs");
    HS_REQUIRE(e != NULL);
    HS_CHECK(e->network && !e->noauto);

    e = hs_fstab_find(&f, "/mnt/net");
    HS_REQUIRE(e != NULL);
    HS_CHECK(e->network);

    e = hs_fstab_find(&f, "/mnt/auto");
    HS_REQUIRE(e != NULL);
    HS_CHECK(e->noauto && !e->nofail);
    hs_fstab_free(&f);
}

static void test_order_by_depth(void)
{
    /* Parents before children, siblings by name, whatever the file order. */
    static const char text[] = "/dev/sdz1 /a/b/c ext4 defaults 0 0\n"
                               "/dev/sdz2 /a/b ext4 defaults 0 0\n"
                               "/dev/sdz3 / ext4 defaults 0 1\n"
                               "/dev/sdz4 /a ext4 defaults 0 0\n"
                               "/dev/sdz5 /var ext4 defaults 0 0\n";
    static const char *const want[] = { "/", "/a", "/var", "/a/b", "/a/b/c" };
    struct hs_fstab f;
    size_t i;

    HS_EQ_I64(hs_fstab_parse(text, &f), 0);
    hs_fstab_order(&f);
    HS_EQ_U64(f.len, HS_ARRAY_LEN(want));
    for (i = 0; i < HS_ARRAY_LEN(want); i++)
        HS_EQ_STR(f.items[i].where, want[i]);
    hs_fstab_free(&f);
}

static void test_under_and_skip_reasons(void)
{
    struct hs_fstab f;

    /* Under is a path question, not a prefix question. */
    HS_CHECK(hs_fstab_under("/mnt/data/sub", "/mnt/data"));
    HS_CHECK(hs_fstab_under("/mnt/data", "/mnt/data"));
    HS_CHECK(!hs_fstab_under("/mnt/database", "/mnt/data"));
    HS_CHECK(!hs_fstab_under("/mnt", "/mnt/data"));
    HS_CHECK(!hs_fstab_under("/mnt/data", ""));
    HS_CHECK(hs_fstab_under("/", "/"));

    HS_EQ_I64(hs_fstab_parse("/dev/sda1 / ext4 defaults 0 1\n"
                             "/dev/sdb1 /mnt/data ext4 defaults 0 0\n"
                             "/dev/sdc1 none swap sw 0 0\n"
                             "/dev/sdd1 /mnt/skip ext4 noauto 0 0\n"
                             "server:/export /mnt/net nfs defaults 0 0\n"
                             "tmpfs /proc tmpfs defaults 0 0\n"
                             "tmpfs /dev/shm tmpfs defaults 0 0\n"
                             "tmpfs /run/user tmpfs defaults 0 0\n",
                             &f), 0);
    HS_REQUIRE(f.len == 8);
    HS_EQ_I64(hs_fstab_skip_reason(&f.items[0]), HS_FSTAB_SKIP_ROOT);
    HS_EQ_I64(hs_fstab_skip_reason(&f.items[1]), HS_FSTAB_MOUNT);
    HS_EQ_I64(hs_fstab_skip_reason(&f.items[2]), HS_FSTAB_SKIP_SWAP);
    HS_EQ_I64(hs_fstab_skip_reason(&f.items[3]), HS_FSTAB_SKIP_NOAUTO);
    HS_EQ_I64(hs_fstab_skip_reason(&f.items[4]), HS_FSTAB_SKIP_NETWORK);
    /* /proc belongs to S1: a tmpfs over it would hide the machine. */
    HS_EQ_I64(hs_fstab_skip_reason(&f.items[5]), HS_FSTAB_SKIP_OWNED);
    /* A path *inside* /dev is not the same thing: S3c mounts /dev/shm. */
    HS_EQ_I64(hs_fstab_skip_reason(&f.items[6]), HS_FSTAB_MOUNT);
    /* Only the exact path is refused, not the subtree. */
    HS_EQ_I64(hs_fstab_skip_reason(&f.items[7]), HS_FSTAB_MOUNT);
    hs_fstab_free(&f);
}

static void test_flags_and_data(void)
{
    char data[HS_FSTAB_OPTS_MAX];
    unsigned long flags;

    flags = hs_mount_flags("ro,nosuid,nodev,noexec", data, sizeof(data), NULL);
    HS_CHECK((flags & MS_RDONLY) != 0);
    HS_CHECK((flags & MS_NOSUID) != 0);
    HS_CHECK((flags & MS_NODEV) != 0);
    HS_CHECK((flags & MS_NOEXEC) != 0);
    HS_EQ_STR(data, "");

    flags = hs_mount_flags("rw,noauto,nofail,defaults", data,
                                 sizeof(data), NULL);
    HS_CHECK((flags & MS_RDONLY) == 0);
    HS_EQ_STR(data, "");

    /* What mount(2) does not know as a flag has to reach the filesystem as
     * data, and what belongs to fstab or to us must not. */
    flags = hs_mount_flags("rw,errors=remount-ro,_netdev,"
                                 "x-systemd.device-timeout=10,"
                                 "comment=scratch,suid,dev", data,
                                 sizeof(data), NULL);
    HS_EQ_STR(data, "errors=remount-ro");
    HS_CHECK((flags & MS_RDONLY) == 0);

    /* The whole flag vocabulary, so a typo in the table shows up as data
     * leaking to the filesystem or as a flag that never gets set. */
    flags = hs_mount_flags("sync,dirsync,noatime,nodiratime,relatime,"
                                 "strictatime,lazytime,mand,nomand,silent,"
                                 "suid,dev,exec,user,owner,group,nouser,"
                                 "auto,comment=hi,remount", data,
                                 sizeof(data), NULL);
    HS_CHECK((flags & MS_SYNCHRONOUS) != 0);
    HS_CHECK((flags & MS_DIRSYNC) != 0);
    /* atime is one question: noatime, relatime and strictatime are three
     * answers to it, so the last one written wins instead of all three bits
     * being set at once. This list says strictatime last, so that is the only
     * one left -- and noatime's implied nodiratime is taken back with it.
     * (Before the option table had masks this test asserted all four were
     * set, which is what mount(2) would then have been handed: it takes the
     * last bit it sees, so the extra bits were harmless noise rather than a
     * second opinion. Now the answer is computed once, here.) */
    HS_CHECK((flags & MS_NOATIME) == 0);
    /* nodiratime was asked for by name and nothing later contradicts it: it is
     * a separate question from the three answers to "atime at all", so it
     * survives strictatime. Only noatime would have swept it up. */
    HS_CHECK((flags & MS_NODIRATIME) != 0);
    /* mand then nomand is the same "last one wins" story: the pair shares a
     * mask, so the second one takes the bit back instead of being a no-op. */
    HS_CHECK((flags & MS_RELATIME) == 0);
    HS_CHECK((flags & MS_STRICTATIME) != 0);
    HS_CHECK((flags & MS_MANDLOCK) == 0);
    HS_CHECK((flags & MS_SILENT) != 0);
    HS_CHECK((flags & MS_REMOUNT) != 0);
    /* Every one of those is consumed: none of it may reach the filesystem as
     * data (an unknown ext4 option is a failed mount). */
    HS_EQ_STR(data, "");

    flags = hs_mount_flags("rbind", data, sizeof(data), NULL);
    HS_CHECK((flags & MS_BIND) != 0);
    HS_CHECK((flags & MS_REC) != 0);

    flags = hs_mount_flags("bind", data, sizeof(data), NULL);
    HS_CHECK((flags & MS_BIND) != 0);
}

static void test_find_missing(void)
{
    static const char text[] = "/dev/sda2 / ext4 defaults 0 1\n";
    struct hs_fstab f;

    HS_EQ_I64(hs_fstab_parse(text, &f), 0);
    HS_CHECK(hs_fstab_find(&f, "/nope") == NULL);
    HS_CHECK(hs_fstab_find(NULL, "/") == NULL);
    hs_fstab_free(&f);
    /* Freeing twice, and freeing a zeroed struct, are both fine. */
    hs_fstab_free(&f);
}

static void test_bad_arguments(void)
{
    struct hs_fstab f;
    char data[8];

    HS_EQ_I64(hs_fstab_parse(NULL, &f), -EINVAL);
    /* A data buffer too small drops the option instead of truncating it into
     * something the filesystem would misread. */
    (void)hs_mount_flags("errors=remount-ro", data, sizeof(data), NULL);
    HS_EQ_STR(data, "");
}

/* The generator is a pure translation: fstab entry in, unit text out. It is
 * tested here rather than only through the boot test because the escape, the
 * name and the four lines of text are what a `list` shows and what the
 * loader then has to accept -- a wrong name is a mount unit nothing finds. */
static void test_unit_text(void)
{
    struct hs_fstab_entry e;
    char name[128];
    char text[512];

    memset(&e, 0, sizeof(e));
    snprintf(e.what, sizeof(e.what), "/dev/sda1");
    snprintf(e.where, sizeof(e.where), "/var");
    snprintf(e.fstype, sizeof(e.fstype), "ext4");
    snprintf(e.options, sizeof(e.options), "defaults,noatime");
    HS_EQ_I64(hs_fstab_unit_text(&e, NULL, name, sizeof(name), text,
                                 sizeof(text)),
              0);
    HS_EQ_STR(name, "var.mount");
    HS_CHECK(strstr(text, "[Unit]\n") == text);
    HS_CHECK(strstr(text, "Description=Mount /var (from fstab)") != NULL);
    HS_CHECK(strstr(text, "What=/dev/sda1") != NULL);
    HS_CHECK(strstr(text, "Where=/var") != NULL);
    HS_CHECK(strstr(text, "Type=ext4") != NULL);
    HS_CHECK(strstr(text, "Options=defaults,noatime") != NULL);
    HS_CHECK(strstr(text, "[Install]") == NULL);

    /* A nested mount point keeps its shape, so the name of the unit and the
     * directory it mounts cannot drift apart. */
    snprintf(e.where, sizeof(e.where), "/var/lib/docker");
    HS_EQ_I64(hs_fstab_unit_text(&e, NULL, name, sizeof(name), text,
                                 sizeof(text)),
              0);
    HS_EQ_STR(name, "var-lib-docker.mount");

    /* Both buffers refuse to truncate: a half-written unit is a unit that
     * mounts somewhere else. */
    HS_EQ_I64(hs_fstab_unit_text(&e, NULL, name, 4, text, sizeof(text)),
              -ENAMETOOLONG);
    HS_EQ_I64(hs_fstab_unit_text(&e, NULL, name, sizeof(name), text, 16),
              -ENAMETOOLONG);
    HS_EQ_I64(
        hs_fstab_unit_text(NULL, NULL, name, sizeof(name), text, sizeof(text)),
        -EINVAL);

    /* A child of another mount point requires and orders after it: the boot
     * pass skips a child of a failed mount, and a unit that was handed the
     * same line has to reach the same conclusion. */
    snprintf(e.where, sizeof(e.where), "/mnt/data/sub");
    HS_EQ_I64(hs_fstab_unit_text(&e, "mnt-data.mount", name, sizeof(name),
                                 text, sizeof(text)),
              0);
    HS_EQ_STR(name, "mnt-data-sub.mount");
    HS_CHECK(strstr(text, "Gate=mnt-data.mount\n") != NULL);
    HS_CHECK(strstr(text, "Order=after mnt-data.mount\n") != NULL);
    HS_CHECK(strstr(text, "[Mount]\n") != NULL);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "parse-basics", test_parse_basics },
        { "parse-escapes", test_parse_escapes },
        { "parse-skips", test_parse_skips },
        { "parse-duplicates", test_parse_duplicates },
        { "parse-options", test_parse_network_and_noauto },
        { "order-by-depth", test_order_by_depth },
        { "flags-and-data", test_flags_and_data },
        { "find-missing", test_find_missing },
        { "under-and-reasons", test_under_and_skip_reasons },
        { "bad-arguments", test_bad_arguments },
        { "unit-text", test_unit_text },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
