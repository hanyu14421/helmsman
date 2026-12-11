/*
 * /etc/fstab: read it, decode it, order it, mount it (S5.5).
 *
 * The parsing half is pure and tested on machines that cannot mount; the
 * mounting half is a loop over the ordered plan with three rules that decide
 * what a failure means:
 *
 *   noauto   -- in the file, but boot does not mount it
 *   nofail   -- a failure is logged and boot continues
 *   neither  -- a failure is the stage's failure (and the machine is broken)
 *
 * Mounting the same point twice nests one filesystem inside another, so
 * duplicates collapse to the last entry -- the same rule the root entry has
 * always had in fstab(5).
 */
#include "helmsman/boot.h"
#include "helmsman/file.h"
#include "helmsman/log.h"
#include "helmsman/str.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/mount.h>
#include <sys/stat.h>

#include "internal.h"

static bool is_space(char c)
{
    return c == ' ' || c == '\t';
}

/* Decodes one fstab field: octal escapes are how fstab writes a space, a tab
 * or a backslash inside a path. Anything else after a backslash is kept as it
 * is, which is what mount(8) does. */
static void decode_field(const char *in, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    size_t i = 0;

    while (i < n && o + 1 < cap) {
        if (in[i] == '\\' && i + 3 < n && in[i + 1] >= '0' &&
            in[i + 1] <= '7' && in[i + 2] >= '0' && in[i + 2] <= '7' &&
            in[i + 3] >= '0' && in[i + 3] <= '7') {
            int v = (in[i + 1] - '0') * 64 + (in[i + 2] - '0') * 8 +
                    (in[i + 3] - '0');

            if (v > 0 && v < 256) {
                out[o++] = (char)v;
                i += 4;
                continue;
            }
        }
        out[o++] = in[i++];
    }
    out[o] = '\0';
}

static bool has_option(const char *options, const char *name)
{
    const char *p = options;
    size_t n = strlen(name);

    while (*p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);

        if (len == n && strncmp(p, name, n) == 0)
            return true;
        if (!comma)
            break;
        p = comma + 1;
    }
    return false;
}

/* Filesystems whose mount() blocks until the network answers. */
static bool network_type(const char *fstype)
{
    static const char *const types[] = { "nfs", "nfs4", "cifs", "smb3",
                                         "smbfs", "ncpfs", "9p", "ceph",
                                         "glusterfs", "afs", "sshfs" };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(types); i++) {
        if (strcmp(fstype, types[i]) == 0)
            return true;
    }
    return false;
}

/* Splits a line into at most six whitespace-separated fields; fstab(5) has
 * six. Returns the count. */
static size_t split_fields(char *line, char *fields[], size_t max)
{
    size_t n = 0;
    char *p = line;

    while (*p && n < max) {
        while (*p && is_space(*p))
            p++;
        if (!*p || *p == '#')
            break;
        fields[n++] = p;
        while (*p && !is_space(*p))
            p++;
        if (*p)
            *p++ = '\0';
    }
    return n;
}

/* Absolute, and no "." or ".." component anywhere: "/a/./b" and "/a/b" are
 * the same directory to the kernel but not to a person reading the log, and
 * ".." is how a mount point escapes the tree it claims to be in. */
/* A swap entry has no mount point: fstab(5) writes `none` there, and
 * refusing it would turn every swap line into "line ignored", which is both
 * wrong and louder than the notice it deserves. */
static bool swap_where(const char *w, const char *fstype)
{
    return w && fstype && strcmp(w, "none") == 0 &&
           strcmp(fstype, "swap") == 0;
}

static bool mountable_where(const char *w)
{
    const char *p = w;

    if (!w || w[0] != '/')
        return false;
    while (*p) {
        if (p[0] == '/' && p[1] == '.' &&
            (p[2] == '/' || p[2] == '\0'))
            return false;
        if (p[0] == '/' && p[1] == '.' && p[2] == '.' &&
            (p[3] == '/' || p[3] == '\0'))
            return false;
        p++;
    }
    return true;
}

static struct hs_fstab_entry *push(struct hs_fstab *f)
{
    struct hs_fstab_entry *item;

    if (f->len == f->cap) {
        size_t cap = f->cap ? f->cap * 2 : 8;
        struct hs_fstab_entry *grown;

        if (cap > HS_FSTAB_MAX_ENTRIES)
            cap = HS_FSTAB_MAX_ENTRIES;
        if (f->len >= cap)
            return NULL;
        grown = realloc(f->items, cap * sizeof(*grown));
        if (!grown)
            return NULL;
        f->items = grown;
        f->cap = cap;
    }
    item = &f->items[f->len++];
    memset(item, 0, sizeof(*item));
    return item;
}

int hs_fstab_parse(const char *text, struct hs_fstab *out)
{
    char *copy;
    char *line;

    if (!text || !out)
        return -EINVAL;
    memset(out, 0, sizeof(*out));
    copy = hs_strdup(text);
    if (!copy)
        return -ENOMEM;

    for (line = copy; line && *line;) {
        char *eol = strchr(line, '\n');
        char *fields[6];
        size_t nf;
        size_t i;
        struct hs_fstab_entry *e;

        if (eol)
            *eol = '\0';
        nf = split_fields(line, fields, HS_ARRAY_LEN(fields));
        line = eol ? eol + 1 : NULL;
        if (nf == 0)
            continue; /* blank or a comment: not something to warn about */
        if (nf < 4) {
            out->skipped++;
            continue;
        }
        e = push(out);
        if (!e) {
            /* More entries than we keep: count the rest as ignored rather
             * than failing the whole stage on a line 65 of fstab. */
            out->skipped++;
            continue;
        }
        decode_field(fields[0], strlen(fields[0]), e->what, sizeof(e->what));
        decode_field(fields[1], strlen(fields[1]), e->where, sizeof(e->where));
        decode_field(fields[2], strlen(fields[2]), e->fstype, sizeof(e->fstype));
        decode_field(fields[3], strlen(fields[3]), e->options,
                     sizeof(e->options));
        /* A mount point that is not absolute cannot be mounted, and one with
         * a dot component means something different than it looks. */
        if (!mountable_where(e->where) &&
            !swap_where(e->where, e->fstype)) {
            out->skipped++;
            out->len--;
            continue;
        }
        e->noauto = has_option(e->options, "noauto");
        e->nofail = has_option(e->options, "nofail");
        e->network = has_option(e->options, "_netdev") ||
                     network_type(e->fstype);
        e->passno = 0;
        if (nf >= 6) {
            char *end = NULL;
            long v = strtol(fields[5], &end, 10);

            if (end && *end == '\0' && v > 0 && v <= 9)
                e->passno = (int)v;
        }
        /* Strip a trailing slash so "/usr/" and "/usr" are one mount point. */
        i = strlen(e->where);
        while (i > 1 && e->where[i - 1] == '/')
            e->where[--i] = '\0';
        /* Duplicate mount point: the later line wins, as it does for "/". */
        for (i = 0; i + 1 < out->len; i++) {
            if (strcmp(out->items[i].where, e->where) == 0) {
                out->items[i] = *e;
                out->len--;
                break;
            }
        }
    }
    free(copy);
    return 0;
}

void hs_fstab_free(struct hs_fstab *f)
{
    if (!f)
        return;
    free(f->items);
    f->items = NULL;
    f->len = 0;
    f->cap = 0;
}

static int depth(const char *path)
{
    int d = 0;
    const char *p;

    for (p = path; *p; p++) {
        if (*p == '/')
            d++;
    }
    return d;
}

static int by_mount_order(const void *a, const void *b)
{
    const struct hs_fstab_entry *x = a;
    const struct hs_fstab_entry *y = b;
    int dx = depth(x->where);
    int dy = depth(y->where);

    if (dx != dy)
        return dx < dy ? -1 : 1;
    return strcmp(x->where, y->where);
}

void hs_fstab_order(struct hs_fstab *f)
{
    if (!f || f->len < 2)
        return;
    qsort(f->items, f->len, sizeof(f->items[0]), by_mount_order);
}

const struct hs_fstab_entry *hs_fstab_find(const struct hs_fstab *f,
                                           const char *where)
{
    size_t i;

    if (!f || !where)
        return NULL;
    for (i = 0; i < f->len; i++) {
        if (strcmp(f->items[i].where, where) == 0)
            return &f->items[i];
    }
    return NULL;
}

/* ---- option translation -------------------------------------------------- */

static const struct {
    const char *name;
    unsigned long flag;
} flag_table[] = {
    { "ro", MS_RDONLY },       { "rw", 0 },
    { "nosuid", MS_NOSUID },
    { "suid", 0 },             { "nodev", MS_NODEV },
    { "dev", 0 },              { "noexec", MS_NOEXEC },
    { "exec", 0 },             { "sync", MS_SYNCHRONOUS },
    { "dirsync", MS_DIRSYNC }, { "noatime", MS_NOATIME },
    { "nodiratime", MS_NODIRATIME }, { "relatime", MS_RELATIME },
    { "strictatime", MS_STRICTATIME }, { "lazytime", 0 },
    { "mand", MS_MANDLOCK },   { "nomand", 0 },
    { "silent", MS_SILENT },   { "bind", MS_BIND },
    { "rbind", MS_BIND | MS_REC }, { "remount", MS_REMOUNT },
};

/* Options that mean something to fstab or to us, not to mount(2): they must
 * not be forwarded as filesystem data. */
static bool consumed(const char *opt, size_t len)
{
#define IS(s) (len == strlen(s) && strncmp(opt, s, len) == 0)
    size_t i;

    if (IS("defaults") || IS("auto") || IS("noauto") || IS("nofail") ||
        IS("nouser") || IS("user") || IS("owner") || IS("group") ||
        IS("_netdev") || IS("comment") || IS("x-mount.mkdir"))
        return true;
    if (len > 11 && strncmp(opt, "x-systemd.", 10) == 0)
        return true;
    if (len > 9 && strncmp(opt, "comment=", 8) == 0)
        return true;
    for (i = 0; i < HS_ARRAY_LEN(flag_table); i++) {
        if (strlen(flag_table[i].name) == len &&
            strncmp(flag_table[i].name, opt, len) == 0)
            return true;
    }
    return false;
#undef IS
}

unsigned long hs_fstab_mount_flags(const char *options, char *data,
                                   size_t cap)
{
    unsigned long flags = 0;
    size_t used = 0;
    const char *p = options ? options : "";

    if (data && cap > 0)
        data[0] = '\0';
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        size_t i;

        for (i = 0; i < HS_ARRAY_LEN(flag_table); i++) {
            if (strlen(flag_table[i].name) == len &&
                strncmp(flag_table[i].name, p, len) == 0)
                flags |= flag_table[i].flag;
        }
        if (!consumed(p, len) && data && cap > 0) {
            size_t need = len + (used ? 1 : 0);

            if (used + need + 1 < cap) {
                if (used)
                    data[used++] = ',';
                memcpy(data + used, p, len);
                used += len;
                data[used] = '\0';
            }
        }
        if (!comma)
            break;
        p = comma + 1;
    }
    return flags;
}

/* ---- S5.5 ---------------------------------------------------------------- */

/* Is something mounted at `where`? A mount point's device differs from its
 * parent directory's -- the rule findmnt uses. Not perfect (a bind mount of
 * the same device is invisible), but it never claims a mount that is not
 * there, and re-mounting what is already mounted is the worse mistake. */
static bool is_mount_point(const char *where)
{
    char parent[HS_FSTAB_WHERE_MAX + 8];
    struct stat a;
    struct stat b;
    char *slash;

    if (stat(where, &a) != 0)
        return false;
    (void)snprintf(parent, sizeof(parent), "%s", where);
    slash = strrchr(parent, '/');
    if (!slash)
        return false;
    if (slash == parent)
        (void)snprintf(parent, sizeof(parent), "/");
    else
        *slash = '\0';
    if (stat(parent, &b) != 0)
        return false;
    return a.st_dev != b.st_dev;
}

/* Creates the mount point, parents included. */
static int make_where(const char *where)
{
    return hs_boot_mkdir_p(where);
}


/* Is `where` the same path as `parent`, or below it? /mnt/data/sub is under
 * /mnt/data; /mnt/database is not under /mnt/data, even though its bytes
 * start the same way. */
bool hs_fstab_under(const char *where, const char *parent)
{
    size_t n = strlen(parent);

    if (n == 0)
        return false;
    if (strncmp(where, parent, n) != 0)
        return false;
    return where[n] == '\0' || where[n] == '/';
}

/* Mount points this boot has already done its own way. A tmpfs over /proc is
 * not a mount, it is a broken machine: every later open() of /proc/mounts
 * reads a directory that belongs to nobody. fstab asking for one of these is
 * a configuration error worth naming, not worth obeying. */
static bool owned_by_boot(const char *where)
{
    static const char *const owned[] = { "/proc", "/sys", "/dev", "/run" };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(owned); i++) {
        if (strcmp(where, owned[i]) == 0)
            return true;
    }
    return false;
}

/* The first reason this entry must not be mounted at boot, or 0. The order is
 * the order the reasons are worth reporting in: the root belongs to S5, swap
 * needs swapon, noauto is an explicit "not now", the network is not up yet,
 * and the machine paths belong to S1 through S4. */
enum hs_fstab_skip hs_fstab_skip_reason(const struct hs_fstab_entry *e)
{
    if (strcmp(e->where, "/") == 0)
        return HS_FSTAB_SKIP_ROOT;
    if (strcmp(e->fstype, "swap") == 0)
        return HS_FSTAB_SKIP_SWAP;
    if (e->noauto)
        return HS_FSTAB_SKIP_NOAUTO;
    if (e->network)
        return HS_FSTAB_SKIP_NETWORK;
    if (owned_by_boot(e->where))
        return HS_FSTAB_SKIP_OWNED;
    return HS_FSTAB_MOUNT;
}

/* Remembers a mount point that failed, for the children that follow it. */
static void remember_failed(const char **at, size_t *n, const char *where)
{
    if (*n < HS_FSTAB_MAX_ENTRIES)
        at[(*n)++] = where;
}

int hs_boot_fstab_mount(struct hs_boot *b, size_t *mounted, size_t *failed)
{
    char full[BOOT_PATH_MAX];
    char data[HS_FSTAB_OPTS_MAX];
    char path[BOOT_PATH_MAX];
    struct hs_fstab fstab;
    char *text;
    /* Mount points that failed, by the string in the plan: a child of one of
     * them must not be mounted. */
    const char *broken_at[HS_FSTAB_MAX_ENTRIES];
    size_t broken = 0;
    size_t len = 0;
    size_t i;
    int rc = 0;

    if (mounted)
        *mounted = 0;
    if (failed)
        *failed = 0;
    if (hs_boot_path(b, path, sizeof(path), "/etc/fstab") != 0)
        return -ENAMETOOLONG;
    text = hs_file_read(path, 64 * 1024, &len);
    if (!text) {
        if (errno == ENOENT) {
            hs_log(HS_LOG_INFO, "boot S5.5: no %s, nothing to mount", path);
            return 0;
        }
        /* A file that is there but cannot be read (too big, EACCES) is not
         * "nothing to mount": that would boot a machine with empty /var and
         * no explanation. */
        hs_log(HS_LOG_ERR, "boot S5.5: cannot read %s: %s", path,
               strerror(errno));
        return -errno;
    }
    if (hs_fstab_parse(text, &fstab) != 0) {
        free(text);
        return -ENOMEM;
    }
    free(text);
    hs_fstab_order(&fstab);

    for (i = 0; i < fstab.len; i++) {
        const struct hs_fstab_entry *e = &fstab.items[i];
        unsigned long flags;
        size_t j;
        int mrc;

        switch (hs_fstab_skip_reason(e)) {
        case HS_FSTAB_SKIP_ROOT:
            continue; /* S5 owns the root */
        case HS_FSTAB_SKIP_SWAP:
            hs_log(HS_LOG_NOTICE, "boot S5.5 fstab: swap %s not enabled by "
                                  "this stage", e->what);
            continue;
        case HS_FSTAB_SKIP_NOAUTO:
            hs_log(HS_LOG_INFO, "boot S5.5 fstab: %s noauto, not mounted",
                   e->where);
            continue;
        case HS_FSTAB_SKIP_NETWORK:
            hs_log(HS_LOG_NOTICE, "boot S5.5 fstab: %s needs the network, "
                                  "not mounted at boot", e->where);
            continue;
        case HS_FSTAB_SKIP_OWNED:
            hs_log(HS_LOG_WARN, "boot S5.5 fstab: %s is mounted by the boot "
                                "itself, ignored", e->where);
            continue;
        case HS_FSTAB_MOUNT:
            break;
        }

        /* A child of a mount point that just failed has nowhere to go: the
         * directory would be created on whatever is beneath the missing
         * filesystem, so the mount would "succeed" in the wrong place and
         * hide the failure. Ordering already put the parent first. */
        for (j = 0; j < broken; j++) {
            if (!hs_fstab_under(e->where, broken_at[j]))
                continue;
            hs_log(HS_LOG_WARN, "boot S5.5 fstab: %s sits under %s, which "
                                "failed", e->where, broken_at[j]);
            if (failed)
                (*failed)++;
            break;
        }
        if (j < broken)
            continue;

        if (hs_boot_path(b, full, sizeof(full), e->where) != 0) {
            if (failed)
                (*failed)++;
            remember_failed(broken_at, &broken, e->where);
            if (!e->nofail && rc == 0)
                rc = -ENAMETOOLONG;
            continue;
        }
        if (is_mount_point(full)) {
            hs_log(HS_LOG_INFO, "boot S5.5 fstab: %s already mounted",
                   e->where);
            continue;
        }
        mrc = make_where(full);
        if (mrc == 0) {
            flags = hs_fstab_mount_flags(e->options, data, sizeof(data));
            mrc = mount(e->what, full, e->fstype, flags, data[0] ? data : NULL);
            if (mrc != 0)
                mrc = -errno;
        }
        if (mrc == 0) {
            if (mounted)
                (*mounted)++;
            hs_log(HS_LOG_INFO, "boot S5.5 fstab: mounted %s on %s",
                   e->what, e->where);
            continue;
        }
        if (failed)
            (*failed)++;
        remember_failed(broken_at, &broken, e->where);
        /* nofail means "this machine still boots"; anything else means the
         * stage failed, and S5's contract says a failed stage is FATAL. */
        if (e->nofail) {
            hs_log(HS_LOG_WARN, "boot S5.5 fstab: %s failed (%s), nofail",
                   e->where, strerror(-mrc));
        } else {
            hs_log(HS_LOG_ERR, "boot S5.5 fstab: %s failed: %s", e->where,
                   strerror(-mrc));
            if (rc == 0)
                rc = mrc;
        }
    }
    if (fstab.skipped > 0)
        hs_log(HS_LOG_WARN, "boot S5.5 fstab: %zu line(s) ignored",
               fstab.skipped);
    hs_fstab_free(&fstab);
    return rc;
}

/* ---- the S5.5 stage ------------------------------------------------------ */

static int s55_pre(struct hs_boot *b)
{
    char path[BOOT_PATH_MAX];
    struct hs_fstab fstab;
    char *text;
    size_t len = 0;
    size_t i;
    int rc;

    if (hs_boot_path(b, path, sizeof(path), "/etc/fstab") != 0)
        return -ENAMETOOLONG;
    text = hs_file_read(path, 64 * 1024, &len);
    if (!text)
        return errno == ENOENT ? 1 : -errno;
    rc = hs_fstab_parse(text, &fstab);
    free(text);
    if (rc < 0)
        return rc;
    for (i = 0; i < fstab.len; i++) {
        const struct hs_fstab_entry *e = &fstab.items[i];

        if (strcmp(e->where, "/") == 0 || e->noauto ||
            strcmp(e->fstype, "swap") == 0)
            continue;
        hs_fstab_free(&fstab);
        return 0;
    }
    hs_fstab_free(&fstab);
    hs_log(HS_LOG_INFO, "boot S5.5: fstab has nothing to mount at boot");
    return 1;
}

static int s55_exec(struct hs_boot *b)
{
    return hs_boot_fstab_mount(b, NULL, NULL);
}

static int s55_verify(struct hs_boot *b)
{
    (void)b;
    return 0;
}

const struct hs_stage hs_stage_s5_5 = { "S5.5", "fstab", true, false, s55_pre,
                                        s55_exec, s55_verify };
