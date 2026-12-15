/*
 * An option string into mount(2) flags and filesystem data.
 *
 * The table is data, not a chain of comparisons: each entry says which bits it
 * sets, which bits it clears first, and whether it sets or clears them. The
 * middle column is what makes order irrelevant within a family -- `ro,rw` and
 * `rw,ro` both end with the flags of whichever came last, which is what the
 * kernel would do if it were handed both, and `atime` clears the whole
 * noatime/relatime/strictatime family instead of the two bits libmount happens
 * to name.
 *
 * Anything with an "=" is filesystem data and is passed through untouched:
 * mount(2) cannot know what "size=256m" means for a given filesystem, and a
 * table that tried would drop the options of every filesystem it never heard
 * of. A word without "=" that is not in the table is forwarded as data too,
 * because "discard" and "acl" are real valueless options -- but it is also
 * reported, and a mount unit refuses to mount on it unless SloppyOptions= says
 * otherwise. For fstab the caller passes NULL and keeps the old behaviour:
 * S5.5 mounts what the administrator wrote, typos included.
 */
#include "helmsman/compat.h"
#include "helmsman/mount.h"

#include <errno.h>
#include <string.h>

#include <sys/mount.h>

#ifndef MS_NOSYMFOLLOW
#define MS_NOSYMFOLLOW 256
#endif
#ifndef MS_LAZYTIME
#define MS_LAZYTIME (1 << 25)
#endif

/* atime is one question with three answers -- noatime, relatime, strictatime --
 * so those three clear each other and the last one written wins. nodiratime is
 * a separate question ("and for directories?"), which is why it clears only
 * itself; noatime happens to imply it, and "atime" takes it back. */
#define MS_ATIME_BASE (MS_NOATIME | MS_RELATIME | MS_STRICTATIME)

struct hs_flag {
    const char *name;
    unsigned long id;   /* the bits that end up set (or cleared, with invert) */
    unsigned long mask; /* the bits cleared before applying id */
    bool invert;
};

static const struct hs_flag flags[] = {
    /* access mode */
    { "ro", MS_RDONLY, MS_RDONLY, false },
    { "rw", MS_RDONLY, MS_RDONLY, true },
    /* permissions and execution */
    { "nosuid", MS_NOSUID, MS_NOSUID, false },
    { "suid", MS_NOSUID, MS_NOSUID, true },
    { "nodev", MS_NODEV, MS_NODEV, false },
    { "dev", MS_NODEV, MS_NODEV, true },
    { "noexec", MS_NOEXEC, MS_NOEXEC, false },
    { "exec", MS_NOEXEC, MS_NOEXEC, true },
    { "nosymfollow", MS_NOSYMFOLLOW, MS_NOSYMFOLLOW, false },
    { "symfollow", MS_NOSYMFOLLOW, MS_NOSYMFOLLOW, true },
    /* write behaviour */
    { "sync", MS_SYNCHRONOUS, MS_SYNCHRONOUS, false },
    { "async", MS_SYNCHRONOUS, MS_SYNCHRONOUS, true },
    { "dirsync", MS_DIRSYNC, MS_DIRSYNC, false },
    { "lazytime", MS_LAZYTIME, MS_LAZYTIME, false },
    { "nolazytime", MS_LAZYTIME, MS_LAZYTIME, true },
    { "mand", MS_MANDLOCK, MS_MANDLOCK, false },
    { "nomand", MS_MANDLOCK, MS_MANDLOCK, true },
    /* atime family: one question, so one mask */
    /* noatime is stronger than "and for directories": the kernel stops
     * updating any atime once it sees MS_NOATIME, so setting MS_NODIRATIME as
     * well would add a bit that says nothing -- and would then survive a later
     * relatime, which is the kind of leftover this table exists to prevent. */
    { "noatime", MS_NOATIME, MS_ATIME_BASE, false },
    { "atime", 0, MS_ATIME_BASE | MS_NODIRATIME, false },
    { "nodiratime", MS_NODIRATIME, MS_NODIRATIME, false },
    { "diratime", MS_NODIRATIME, MS_NODIRATIME, true },
    { "relatime", MS_RELATIME, MS_ATIME_BASE, false },
    { "norelatime", MS_RELATIME, MS_RELATIME, true },
    { "strictatime", MS_STRICTATIME, MS_ATIME_BASE, false },
    { "nostrictatime", MS_STRICTATIME, MS_STRICTATIME, true },
    /* structure of the mount itself */
    { "bind", MS_BIND, MS_BIND, false },
    { "rbind", MS_BIND | MS_REC, MS_BIND | MS_REC, false },
    { "rec", MS_REC, MS_REC, false },
    { "move", MS_MOVE, MS_MOVE, false },
    { "remount", MS_REMOUNT, MS_REMOUNT, false },
    { "silent", MS_SILENT, MS_SILENT, false },
    { "loud", MS_SILENT, MS_SILENT, true },
};

/* fstab words and ours: they say who may mount what and when, which is not
 * mount(2)'s business and must never reach the filesystem as data. */
static const char *const ignored[] = {
    "defaults", "auto", "noauto", "nofail", "fail", "user", "nouser",
    "users", "owner", "group", "_netdev", "comment", "x-mount.mkdir",
    "x-mount.subdir",
};

static bool name_is(const char *opt, size_t len, const char *name)
{
    return strlen(name) == len && strncmp(name, opt, len) == 0;
}

static bool is_ignored(const char *opt, size_t len)
{
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(ignored); i++) {
        if (name_is(opt, len, ignored[i]))
            return true;
    }
    /* Unknown but namespaced: systemd's convention, documented as ours too.
     * A namespace nobody implements is not a typo. An x-mount.* option is the
     * fstab one ("mkdir the point first"), which boot does unconditionally. */
    if (len > 10 && strncmp(opt, "x-systemd.", 10) == 0)
        return true;
    if (len > 8 && strncmp(opt, "x-mount.", 8) == 0)
        return true;
    if (len > 8 && strncmp(opt, "comment=", 8) == 0)
        return true;
    return false;
}

/* "defaults" is not a flag: it is the absence of the five that fstab calls
 * non-default. */
static unsigned long apply_defaults(unsigned long flags_out)
{
    return flags_out & ~(MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC |
                         MS_SYNCHRONOUS);
}

static void append_data(char *data, size_t cap, size_t *used, const char *opt,
                        size_t len)
{
    size_t need = len + (*used ? 1 : 0);

    if (*used + need + 1 > cap)
        return;
    if (*used)
        data[(*used)++] = ',';
    memcpy(data + *used, opt, len);
    *used += len;
    data[*used] = '\0';
}

unsigned long hs_mount_flags(const char *options, char *data, size_t cap,
                             bool *unknown)
{
    unsigned long out = 0;
    size_t used = 0;
    const char *p = options ? options : "";

    if (data && cap > 0)
        data[0] = '\0';
    if (unknown)
        *unknown = false;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        bool matched = false;
        size_t i;

        if (len == 0) {
            p = comma ? comma + 1 : p + len;
            continue;
        }
        for (i = 0; i < HS_ARRAY_LEN(flags); i++) {
            if (!name_is(p, len, flags[i].name))
                continue;
            out &= ~flags[i].mask;
            if (flags[i].invert)
                out &= ~flags[i].id;
            else
                out |= flags[i].id;
            matched = true;
            break;
        }
        if (!matched && name_is(p, len, "defaults")) {
            out = apply_defaults(out);
            matched = true;
        }
        if (!matched && !is_ignored(p, len)) {
            /* Filesystem data: ours to carry, not ours to understand. A
             * valueless word is legitimate data too ("discard", "acl"), so it
             * is forwarded like the rest -- and reported, because for a unit
             * it is far more likely to be a typo than a filesystem nobody
             * told us about. The caller decides which of the two it is. */
            append_data(data, data ? cap : 0, &used, p, len);
            if (!memchr(p, '=', len) && unknown)
                *unknown = true;
        }
        if (!comma)
            break;
        p = comma + 1;
    }
    return out;
}
