/*
 * The option table, as a table: every assertion here is about which bits one
 * option leaves behind, so a change to the table that changes no answer keeps
 * passing and a change that changes one answer fails on the line that names it.
 */
#include "framework/hs_test.h"

#include "helmsman/mount.h"

#include <string.h>

#include <sys/mount.h>

#ifndef MS_NOSYMFOLLOW
#define MS_NOSYMFOLLOW 256
#endif
#ifndef MS_LAZYTIME
#define MS_LAZYTIME (1 << 25)
#endif

static char data[HS_MOUNT_DATA_MAX];

static unsigned long flags_of(const char *opts, bool *unknown)
{
    memset(data, 0xff, sizeof(data));
    return hs_mount_flags(opts, data, sizeof(data), unknown);
}

static void test_access_mode(void)
{
    bool unknown = true;

    /* Nothing said is nothing set: the kernel's default is rw, and mounting
     * read-only because we failed to parse is the failure that looks like a
     * broken filesystem. */
    HS_EQ_U64(flags_of("", &unknown), 0);
    HS_CHECK(!unknown);
    HS_EQ_U64(flags_of("rw", NULL), 0);
    HS_EQ_U64(flags_of("ro", NULL), MS_RDONLY);
    /* last one wins, in both orders */
    HS_EQ_U64(flags_of("ro,rw", NULL), 0);
    HS_EQ_U64(flags_of("rw,ro", NULL), MS_RDONLY);
    /* rw also takes back a read-only remount, which is the case a "set the
     * bit, never clear it" table gets wrong. Two remounts in and out: only
     * MS_REMOUNT itself is left, which is what reload will pass. */
    HS_EQ_U64(flags_of("ro,remount,rw,remount", NULL), MS_REMOUNT);
}

static void test_atime_family(void)
{
    /* Choosing one answer clears the other two. */
    HS_EQ_U64(flags_of("noatime", NULL), MS_NOATIME);
    HS_EQ_U64(flags_of("relatime", NULL), MS_RELATIME);
    HS_EQ_U64(flags_of("strictatime", NULL), MS_STRICTATIME);
    HS_EQ_U64(flags_of("noatime,relatime", NULL), MS_RELATIME);
    HS_EQ_U64(flags_of("relatime,noatime", NULL), MS_NOATIME);
    HS_EQ_U64(flags_of("strictatime,relatime", NULL), MS_RELATIME);
    /* "atime" is the default, so it clears all of them rather than setting
     * anything. */
    HS_EQ_U64(flags_of("noatime,atime", NULL), 0);
    HS_EQ_U64(flags_of("strictatime,atime", NULL), 0);
    /* Directory atime is its own question: asking for it must not disturb the
     * file-level choice, and vice versa. */
    HS_EQ_U64(flags_of("relatime,nodiratime", NULL),
              MS_RELATIME | MS_NODIRATIME);
    HS_EQ_U64(flags_of("noatime,diratime", NULL), MS_NOATIME);
    /* The negative forms clear exactly their own bit. */
    HS_EQ_U64(flags_of("relatime,norelatime", NULL), 0);
    HS_EQ_U64(flags_of("strictatime,nostrictatime", NULL), 0);
}

static void test_permissions(void)
{
    HS_EQ_U64(flags_of("nosuid,nodev,noexec", NULL),
              MS_NOSUID | MS_NODEV | MS_NOEXEC);
    HS_EQ_U64(flags_of("nosuid,suid", NULL), 0);
    HS_EQ_U64(flags_of("nodev,dev,noexec,exec", NULL), 0);
    HS_EQ_U64(flags_of("sync", NULL), MS_SYNCHRONOUS);
    HS_EQ_U64(flags_of("sync,async", NULL), 0);
    HS_EQ_U64(flags_of("mand,nomand", NULL), 0);
    HS_EQ_U64(flags_of("lazytime", NULL), MS_LAZYTIME);
    HS_EQ_U64(flags_of("lazytime,nolazytime", NULL), 0);
    HS_EQ_U64(flags_of("nosymfollow", NULL), MS_NOSYMFOLLOW);
    HS_EQ_U64(flags_of("nosymfollow,symfollow", NULL), 0);
}

static void test_defaults(void)
{
    /* "defaults" is the absence of the five non-default bits, not a flag. */
    HS_EQ_U64(flags_of("defaults", NULL), 0);
    HS_EQ_U64(flags_of("ro,nosuid,nodev,noexec,sync,defaults", NULL), 0);
    HS_EQ_U64(flags_of("defaults,ro", NULL), MS_RDONLY);
    /* and it says nothing about the ones it does not name */
    HS_EQ_U64(flags_of("defaults,noatime", NULL), MS_NOATIME);
}

static void test_data(void)
{
    bool unknown = true;

    /* Everything with "=" is the filesystem's, in order, verbatim. */
    HS_EQ_U64(flags_of("mode=1777,gid=5", &unknown), 0);
    HS_CHECK(!unknown);
    HS_EQ_STR(data, "mode=1777,gid=5");
    HS_EQ_U64(flags_of("nosuid,mode=0755,errors=remount-ro", NULL), MS_NOSUID);
    HS_EQ_STR(data, "mode=0755,errors=remount-ro");
    /* A valueless word we do not know is data too -- "discard" is a real ext4
     * option -- but it is reported, so a unit can refuse it as a typo while
     * fstab still mounts what the administrator wrote. */
    HS_EQ_U64(flags_of("discard", &unknown), 0);
    HS_CHECK(unknown);
    HS_EQ_STR(data, "discard");
    HS_EQ_U64(flags_of("noatimee", &unknown), 0);
    HS_CHECK(unknown);
    HS_EQ_STR(data, "noatimee");
    /* Nothing left over is the empty string, not a comma or a stray space. */
    HS_EQ_U64(flags_of("ro,noatime", NULL), MS_RDONLY | MS_NOATIME);
    HS_EQ_STR(data, "");
    HS_EQ_U64(hs_mount_flags(NULL, data, sizeof(data), NULL), 0);
    HS_EQ_STR(data, "");
}

static void test_fstab_words(void)
{
    bool unknown = true;

    /* Who may mount, and when, is not mount(2)'s business: these must not
     * reach the filesystem as data, or ext4 is handed "nofail" and fails. */
    HS_EQ_U64(flags_of("defaults,noauto,nofail,_netdev,comment=hi", &unknown),
              0);
    HS_CHECK(!unknown);
    HS_EQ_STR(data, "");
    HS_EQ_U64(flags_of("x-mount.mkdir=0755", &unknown), 0);
    HS_CHECK(!unknown);
    HS_EQ_STR(data, "");
    HS_EQ_U64(flags_of("x-systemd.device-timeout=10s", &unknown), 0);
    HS_CHECK(!unknown);
    HS_EQ_STR(data, "");
}

static void test_overflow_and_junk(void)
{
    char small[8];

    /* A data string that does not fit is dropped at an option boundary, not
     * split in the middle of one. */
    HS_EQ_U64(hs_mount_flags("aa=1,bb=22,cc=333", small, sizeof(small), NULL),
              0);
    HS_EQ_STR(small, "aa=1");
    /* Empty options between commas are skipped, not forwarded as "". */
    HS_EQ_U64(flags_of("ro,,noatime,", NULL), MS_RDONLY | MS_NOATIME);
    HS_EQ_STR(data, "");
    /* No buffer at all still answers the flag half of the question. */
    HS_EQ_U64(hs_mount_flags("ro,size=1m", NULL, 0, NULL), MS_RDONLY);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "access-mode", test_access_mode },
        { "atime-family", test_atime_family },
        { "permissions", test_permissions },
        { "defaults", test_defaults },
        { "data", test_data },
        { "fstab-words", test_fstab_words },
        { "overflow-and-junk", test_overflow_and_junk },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
