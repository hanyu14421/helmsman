/*
 * What a .mount unit must mean before anything is mounted.
 *
 * The runtime half (mount(2), umount2(2), the four states, reload) lives in
 * src/mount; this file is the part that has to be true at load time, because a
 * mount unit whose name and Where= disagree cannot be referred to by another
 * unit at all, and one whose Where= is not a plain absolute path cannot be
 * recognised in mountinfo afterwards.
 */
#include "helmsman/install.h"
#include "helmsman/mount.h"
#include "helmsman/unit.h"

#include "helmsman/compat.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static bool is_swap(const struct hs_service_config *cfg)
{
    return cfg->mount_type && strcmp(cfg->mount_type, "swap") == 0;
}

/* Is `word` one of the comma-separated options, exactly? "remount" must not
 * match "x-remount" or "remount,x". */
static bool option_present(const char *options, const char *word)
{
    const char *p = options;
    size_t wl = strlen(word);

    while (p && p[0]) {
        const char *comma = strchr(p, ',');
        size_t n = comma ? (size_t)(comma - p) : strlen(p);

        if (n == wl && strncmp(p, word, wl) == 0)
            return true;
        p = comma ? comma + 1 : NULL;
    }
    return false;
}

/* A path a mount unit can own: absolute and already simplified. Not fixed up
 * silently -- normalizing once means two spellings for one mount point, and
 * the spelling is what the unit name is made of. */
static void check_what(const struct hs_service_config *cfg,
                       struct hs_diag_list *diags)
{
    const char *what = cfg->mount_what;

    if (!what || what[0] == '\0') {
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "What= is required: the device, the filesystem name, or "
                    "the path to bind",
                    NULL);
        return;
    }
    /* swapon(2) takes a path to an area or a block device, never a name. */
    if (is_swap(cfg) && what[0] != '/') {
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "What= of a swap unit is the area itself: an absolute "
                    "path to a device or a file", NULL);
        return;
    }
    /* A bare name is a filesystem to mount (tmpfs, proc, sysfs) and a NAME=
     * spelling is the same thing with a tag on it; neither is a path, and
     * neither needs one. What must not happen is a half-written path: it
     * would be read as a filesystem name and fail at mount(2) with ENODEV. */
    if (strcmp(what, "none") == 0)
        return;
    if (what[0] == '/' || strchr(what, '/') == NULL)
        return;
    hs_diag_add(diags, 0, HS_DIAG_ERROR,
                "What= starts like a path but is not absolute: a relative "
                "spelling is read as a filesystem name", NULL);
}

static void check_where(const struct hs_service_config *cfg,
                        struct hs_diag_list *diags)
{
    int rc;

    if (is_swap(cfg)) {
        /* A swap unit has no mount point. Accepting Where= would describe a
         * swap area as mounted somewhere, which never happens. */
        if (cfg->mount_where && cfg->mount_where[0])
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "a swap unit has no mount point: drop Where=, name "
                        "the file after What= instead",
                        NULL);
        return;
    }
    if (!cfg->mount_where || cfg->mount_where[0] == '\0') {
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "Where= is required: the mount point is the unit's "
                    "identity", NULL);
        return;
    }
    rc = hs_mount_where_ok(cfg->mount_where);
    if (rc == 0)
        return;
    if (rc == -ELOOP)
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "Where= is a symbolic link, which mountinfo records under "
                    "its own name; the mount could not be looked up again",
                    "name the path the link resolves to");
    else
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "Where= must be absolute and already simplified: no //, "
                    "/./, /../ or trailing /", NULL);
}

void hs_unit_check_mount(const struct hs_service_config *cfg,
                         struct hs_diag_list *diags)
{
    check_what(cfg, diags);
    check_where(cfg, diags);

    if (cfg->sections & HS_SECTION_SERVICE)
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "[Service] keys belong in a .service unit: a mount or swap "
                    "unit runs nothing and has no process to configure",
                    NULL);
    if (cfg->sections & HS_SECTION_SOCKET)
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "[Socket] keys belong in a .socket unit", NULL);
    if (cfg->sections & HS_SECTION_TIMER)
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "[Timer] keys belong in a .timer unit", NULL);

    /* `remount` has exactly one source: the unit's reload. Accepting it here
     * would make a plain start mean "change what is already there", and the
     * two could never be told apart afterwards. */
    if (cfg->mount_options && option_present(cfg->mount_options, "remount"))
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "Options= contains remount, which is dropped: reload is "
                    "the only way to remount",
                    NULL);

    if (is_swap(cfg)) {
        if (cfg->mount_lazy_unmount)
            hs_diag_add(diags, 0, HS_DIAG_WARN,
                        "LazyUnmount= has no meaning for a swap area: "
                        "swapoff(2) takes no flags", NULL);
        if (cfg->mount_force_unmount)
            hs_diag_add(diags, 0, HS_DIAG_WARN,
                        "ForceUnmount= has no meaning for a swap area", NULL);
        if (cfg->mount_directory_mode != 0755)
            hs_diag_add(diags, 0, HS_DIAG_WARN,
                        "DirectoryMode= has no meaning for a swap area: "
                        "nothing is created", NULL);
    }

    /* The wait exists because a device may not have appeared yet. When What=
     * is a filesystem name (tmpfs, proc) there is nothing to wait for: no
     * path, no ENOENT, and the option can only mislead the reader. */
    if (cfg->mount_device_wait_ms > 0 && cfg->mount_what &&
        cfg->mount_what[0] != '/')
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "DeviceWait= waits for a device to appear, but What= names "
                    "a filesystem: there is nothing to wait for",
                    NULL);
}

bool hs_unit_mount_name(const struct hs_service_config *cfg, char *buf,
                        size_t cap)
{
    char stem[HS_UNIT_NAME_MAX];
    const char *base;
    const char *suffix;
    int n;

    if (!cfg || !buf || cap == 0)
        return false;
    base = is_swap(cfg) ? cfg->mount_what : cfg->mount_where;
    suffix = is_swap(cfg) ? HS_UNIT_SUFFIX_SWAP : HS_UNIT_SUFFIX_MOUNT;
    if (!base || base[0] == '\0')
        return false;
    if (!hs_unit_name_escape(base, stem, sizeof(stem)))
        return false;
    n = snprintf(buf, cap, "%s%s", stem, suffix);
    return n > 0 && (size_t)n < cap;
}

void hs_unit_check_mount_name(const struct hs_service_config *cfg,
                              const char *name, struct hs_diag_list *diags)
{
    char want[HS_UNIT_NAME_MAX];
    char note[HS_UNIT_NAME_MAX + 64];

    if (!cfg || cfg->kind != HS_UNIT_MOUNT || !name)
        return;
    /* Without What=/Where= there is no name to derive; the missing key is
     * already reported, and a second complaint about the file name would
     * point at the symptom instead of the cause. */
    if (!hs_unit_mount_name(cfg, want, sizeof(want)))
        return;
    if (strcmp(name, want) == 0)
        return;
    (void)snprintf(note, sizeof(note), "rename it to %s", want);
    hs_diag_add(diags, 0, HS_DIAG_ERROR,
                "the unit name and the path it names must be the same fact: "
                "the name is what Requires= and Wants= refer to",
                note);
}
