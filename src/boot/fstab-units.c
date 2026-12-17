/*
 * fstab -> .mount units: the generator.
 *
 * dinit and OpenRC mount what fstab says as part of the boot they run; systemd
 * turns the same file into units before it starts anything, and the mounting
 * then happens because a unit was started. This is the second shape without
 * autofs: one unit per line, built from the line, loaded through the ordinary
 * loader, started through the ordinary gate. Nothing watches the kernel for
 * mount events and nothing unmounts because a mount point went idle
 * (DESIGN 10.5.1 has the reasons, the short one being that a timeout-of-idle
 * unmount is a race with whoever is about to open the directory).
 *
 * The units are built *after* the boot stages have mounted their share, which
 * is what makes this cheap: an entry that S5.5 already mounted is an entry
 * whose unit start finds the mount point occupied and adopts it
 * (hs_mount_unit_prepare(): already there, nothing to call). So the generator
 * does not mount, does not fork, and does not touch the kernel -- it only says
 * what exists, in the vocabulary the rest of the manager speaks.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "helmsman/boot.h"
#include "helmsman/file.h"
#include "helmsman/log.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

static const char *skip_name(enum hs_fstab_skip why)
{
    switch (why) {
    case HS_FSTAB_MOUNT:
        return "mounted at boot";
    case HS_FSTAB_SKIP_ROOT:
        return "the root is the boot's own";
    case HS_FSTAB_SKIP_SWAP:
        return "swap is not a mount point";
    case HS_FSTAB_SKIP_NOAUTO:
        return "noauto";
    case HS_FSTAB_SKIP_NETWORK:
        return "needs the network, which is not up yet";
    case HS_FSTAB_SKIP_OWNED:
        return "/proc, /sys, /dev and /run belong to the boot";
    }
    return "unknown";
}

/* The nearest mount point above `where` that is itself a generated unit, or
 * NULL. "Above" is a path prefix, so /mnt/data is the parent of /mnt/data/sub
 * and /mnt/database is not: the boundary is the slash. The longest match wins
 * when the file stacks three deep, because that is the mount the child lands
 * inside. */
static const struct hs_fstab_entry *mount_parent(const struct hs_fstab *f,
                                                 const struct hs_fstab_entry *e)
{
    const struct hs_fstab_entry *best = NULL;
    size_t i;

    for (i = 0; i < f->len; i++) {
        const struct hs_fstab_entry *p = &f->items[i];

        if (p == e || strcmp(p->where, e->where) == 0)
            continue;
        if (!hs_fstab_under(e->where, p->where))
            continue;
        if (hs_fstab_skip_reason(p) != HS_FSTAB_MOUNT)
            continue;
        if (!best || strlen(p->where) > strlen(best->where))
            best = p;
    }
    return best;
}

/* The parent's unit name, or the empty string: the text function takes a
 * name, not an entry, so that the buffer it writes into is the caller's. */
static const char *parent_name(const struct hs_fstab *f,
                               const struct hs_fstab_entry *e, char *buf,
                               size_t cap)
{
    const struct hs_fstab_entry *p = mount_parent(f, e);
    char base[HS_FSTAB_WHERE_MAX];
    int n;

    buf[0] = '\0';
    if (!p)
        return buf;
    if (!hs_unit_name_escape(p->where, base, sizeof(base)))
        return buf;
    n = snprintf(buf, cap, "%s.mount", base);
    if (n < 0 || (size_t)n >= cap)
        buf[0] = '\0';
    return buf;
}

/* Mount unit text for one entry. Pure: the caller owns the buffers, and the
 * name comes back so the log line and the unit agree by construction.
 *
 * `parent` is the name of the mount unit this entry sits inside, or NULL. It
 * becomes Gate= and Order=after : a child of a mount that failed must not be
 * mounted onto the directory the missing filesystem was supposed to cover,
 * and the file already says the child belongs inside the parent. S5.5 skips
 * such a line; a unit has to be told, because a unit is started on its own. */
int hs_fstab_unit_text(const struct hs_fstab_entry *e, const char *parent,
                       char *name, size_t name_cap, char *text,
                       size_t text_cap)
{
    char base[HS_FSTAB_WHERE_MAX];
    int n;

    if (!e || !name || !text)
        return -EINVAL;
    if (!hs_unit_name_escape(e->where, base, sizeof(base)))
        return -ENAMETOOLONG;
    n = snprintf(name, name_cap, "%s.mount", base);
    if (n < 0 || (size_t)n >= name_cap)
        return -ENAMETOOLONG;
    /* No [Install]: this unit is not enabled, it exists because the line
     * exists. AtBoot= defaults to yes, and that is the whole of "mount it
     * at boot" -- the same flag every other unit uses, not a second mechanism
     * for one kind.
     *
     * Description is the mount point because that is what an operator looks
     * for in `list`; What= is in the unit but a device name is longer than the
     * column it would live in. */
    n = snprintf(text, text_cap,
                 "[Unit]\n"
                 "Description=Mount %s (from fstab)\n"
                 "%s%s%s%s"
                 "\n[Mount]\n"
                 "What=%s\n"
                 "Where=%s\n"
                 "Type=%s\n"
                 "Options=%s\n",
                 e->where,
                 parent ? "Gate=" : "", parent ? parent : "",
                 parent ? "\nOrder=after " : "", parent ? parent : "", e->what,
                 e->where, e->fstype, e->options);
    if (n < 0 || (size_t)n >= text_cap)
        return -ENAMETOOLONG;
    return 0;
}

int hs_fstab_generate(struct hs_supervisor *sup, const char *path,
                      size_t *generated)
{
    struct hs_fstab fstab;
    char name[HS_FSTAB_WHERE_MAX + 16];
    char text[HS_FSTAB_WHERE_MAX + HS_FSTAB_WHAT_MAX + HS_FSTAB_OPTS_MAX + 512];
    char err[192];
    char *source;
    size_t len = 0;
    size_t i;
    int rc = 0;

    if (generated)
        *generated = 0;
    if (!sup || !path)
        return -EINVAL;
    source = hs_file_read(path, 64 * 1024, &len);
    if (!source) {
        /* No fstab is a machine with nothing to mount, not an error; a file
         * that exists and cannot be read is worth a line, and still not a
         * reason to keep the rest of the boot from happening. */
        if (errno != ENOENT)
            hs_log_errno(HS_LOG_WARN, errno, "cannot read %s: no mount units",
                         path);
        return 0;
    }
    if (hs_fstab_parse(source, &fstab) != 0) {
        free(source);
        return -ENOMEM;
    }
    free(source);
    hs_fstab_order(&fstab);
    for (i = 0; i < fstab.len; i++) {
        const struct hs_fstab_entry *e = &fstab.items[i];
        char parent[HS_FSTAB_WHERE_MAX + 16];

        /* The same filter the boot pass uses, and for the same reasons: the
         * root belongs to S5, swap to swapon, noauto is "not now", a network
         * filesystem has no network yet, and /proc, /sys, /dev, /run are the
         * boot's own. A unit for any of those would either fight the boot for
         * the same mount point or fail every boot for a reason the file
         * already states. */
        if (hs_fstab_skip_reason(e) != HS_FSTAB_MOUNT) {
            hs_log(HS_LOG_INFO, "fstab: %s is not a mount unit here (%s)",
                   e->where, skip_name(hs_fstab_skip_reason(e)));
            continue;
        }
        if (hs_fstab_unit_text(e, parent_name(&fstab, e, parent,
                                              sizeof(parent)), name,
                               sizeof(name), text, sizeof(text)) != 0) {
            hs_log(HS_LOG_WARN, "fstab: %s does not fit a unit name", e->where);
            continue;
        }
        struct hs_diag_list diags;
        size_t d;

        err[0] = '\0';
        /* The loader writes diagnostics into the list it is given; it does not
         * invent one, and a NULL there is a write through a null pointer
         * (found the loud way, which is the only way this one shows up). Same
         * shape as main's load_unit(): print them, then decide. */
        hs_diag_init(&diags);
        if (hs_supervisor_load_text(sup, name, text, strlen(text), &diags, err,
                                    sizeof(err)) != 0) {
            /* One bad line must not cost the other mounts, which is the same
             * rule the boot pass follows for a single failed mount(2). */
            for (d = 0; d < diags.count; d++)
                hs_log(HS_LOG_ERR, "fstab: %s:%u: %s", name,
                       diags.items[d].lineno, diags.items[d].message);
            hs_log(HS_LOG_ERR, "fstab: %s rejected: %s", name,
                   err[0] ? err : "no diagnostics");
            rc = rc ? rc : -EINVAL;
            continue;
        }
        for (d = 0; d < diags.count; d++)
            hs_log(HS_LOG_WARN, "fstab: %s:%u: %s", name,
                   diags.items[d].lineno, diags.items[d].message);
        hs_log(HS_LOG_NOTICE, "fstab: %s -> %s", e->where, name);
        if (generated)
            (*generated)++;
    }
    hs_fstab_free(&fstab);
    return rc;
}

void hs_fstab_generate_default(struct hs_supervisor *sup, const char *path,
                               const char *root, bool boot_ran)
{
    char prefixed[512];
    const char *file = path;
    size_t generated = 0;

    if (!sup)
        return;
    if (!file) {
        if (getpid() != 1 || !boot_ran)
            return;
        if (root && root[0]) {
            int n = snprintf(prefixed, sizeof(prefixed), "%s/etc/fstab", root);

            if (n < 0 || (size_t)n >= sizeof(prefixed))
                return;
            file = prefixed;
        } else {
            file = "/etc/fstab";
        }
    }
    if (hs_fstab_generate(sup, file, &generated) != 0)
        hs_log(HS_LOG_WARN, "fstab: some lines did not become units");
    hs_log(HS_LOG_NOTICE, "fstab: %zu mount unit(s) from %s", generated, file);
}
