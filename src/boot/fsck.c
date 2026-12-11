/*
 * S5.1: fsck the root, but only when fstab asked for it.
 *
 * Three conditions, all of them from the file rather than from a guess: the
 * root entry's passno is not 0, the root is a block device we can name, and
 * the fsck for that filesystem type exists. Any of them missing means "not
 * our business" and the stage skips, which is what a root on an overlay, a
 * btrfs with check-on-mount, or a container's rootfs gets.
 *
 * fsck's exit codes are a bitfield, not a status: 0 is clean, 1 is "fixed",
 * 2 is "fixed, reboot", 4 "left uncorrected", 8 "operational error", 16
 * "usage". Booting on 2 would run the check again on a still-broken root, so
 * the stage accepts 0 and 1 and fails otherwise -- that lands in recovery,
 * which is the only place a person can decide.
 */
#include "helmsman/boot.h"
#include "helmsman/file.h"
#include "helmsman/log.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/stat.h>
#include <unistd.h>

#include "internal.h"

#define FSCK_TIMEOUT_MS (10 * 60 * 1000)
#define FSCK_DIRS 4

static const char *const fsck_dirs[FSCK_DIRS] = { "/sbin/", "/usr/sbin/",
                                                 "/bin/", "/usr/bin/" };

struct root_check {
    char what[HS_FSTAB_WHAT_MAX];
    char fstype[HS_FSTAB_TYPE_MAX];
    bool wanted;
};

/* Reads fstab and decides whether the root is to be checked. */
static int root_check(const struct hs_boot *b, struct root_check *out)
{
    struct hs_fstab fstab;
    const struct hs_fstab_entry *root;
    char path[BOOT_PATH_MAX];
    char *text;
    size_t len = 0;
    int rc;

    memset(out, 0, sizeof(*out));
    if (hs_boot_path(b, path, sizeof(path), "/etc/fstab") != 0)
        return -ENAMETOOLONG;
    text = hs_file_read(path, 64 * 1024, &len);
    if (!text)
        return 0; /* no fstab: nothing asked for a check */
    rc = hs_fstab_parse(text, &fstab);
    free(text);
    if (rc < 0)
        return rc;
    root = hs_fstab_find(&fstab, "/");
    if (root && root->passno > 0) {
        (void)snprintf(out->what, sizeof(out->what), "%s", root->what);
        (void)snprintf(out->fstype, sizeof(out->fstype), "%s", root->fstype);
        out->wanted = root->fstype[0] != '\0';
    }
    hs_fstab_free(&fstab);
    return 0;
}

/* The tool for this filesystem, or NULL. An empty fstype means "auto", which
 * fsck(8) would sniff -- we do not, because guessing on the root at boot is
 * exactly where a wrong guess is unrecoverable. */
static bool fsck_tool(const char *fstype, char *buf, size_t cap)
{
    size_t i;

    if (!fstype || !fstype[0])
        return false;
    for (i = 0; i < FSCK_DIRS; i++) {
        int n = snprintf(buf, cap, "%sfsck.%s", fsck_dirs[i], fstype);

        if (n < 0 || (size_t)n >= cap)
            return false;
        if (access(buf, X_OK) == 0)
            return true;
    }
    return false;
}

static int s51_pre(struct hs_boot *b)
{
    struct root_check check;
    struct stat st;
    char tool[BOOT_PATH_MAX];
    int rc;

    /* fstab first: it is the question that decides whether anything below
     * matters, and asking it first keeps a tree-based boot from logging a
     * notice about a root nobody asked to check. */
    rc = root_check(b, &check);
    if (rc < 0)
        return rc;
    if (!check.wanted) {
        hs_log(HS_LOG_INFO, "boot S5.1: fstab asks for no root check");
        return 1;
    }
    if (b->root && b->root[0] != '\0' && strcmp(b->root, "/") != 0) {
        hs_log(HS_LOG_INFO, "boot S5.1: --root=%s, not a machine root",
               b->root);
        return 1;
    }
    if (b->in_container) {
        hs_log(HS_LOG_INFO, "boot S5.1: the container runtime checks its own "
                            "root");
        return 1;
    }
    /* UUID= / LABEL= / PARTUUID= would need a resolver here; the path form is
     * the one an initramfs hands over and the one we can verify. */
    if (check.what[0] != '/') {
        hs_log(HS_LOG_NOTICE, "boot S5.1: root device %s is not a path; "
                              "skipping the check", check.what);
        return 1;
    }
    if (stat(check.what, &st) != 0 || !S_ISBLK(st.st_mode)) {
        hs_log(HS_LOG_NOTICE, "boot S5.1: %s is not a block device; skipping "
                              "the check", check.what);
        return 1;
    }
    if (!fsck_tool(check.fstype, tool, sizeof(tool))) {
        hs_log(HS_LOG_NOTICE, "boot S5.1: no fsck.%s; skipping the check",
               check.fstype);
        return 1;
    }
    return 0;
}

static int s51_exec(struct hs_boot *b)
{
    struct root_check check;
    char tool[BOOT_PATH_MAX];
    /* Mutable, because execvp's prototype takes char *: -Wwrite-strings makes
     * a literal const and the cast to take it back would be -Wcast-qual. */
    char opt[] = "-a";
    char *argv[4];
    int rc;

    rc = root_check(b, &check);
    if (rc < 0)
        return rc;
    if (!fsck_tool(check.fstype, tool, sizeof(tool)))
        return -ENOENT; /* it was there at precheck and is gone now */
    argv[0] = tool;
    argv[1] = opt;
    argv[2] = check.what;
    argv[3] = NULL;
    hs_log(HS_LOG_INFO, "boot S5.1: %s -a %s", tool, check.what);
    rc = hs_boot_run_child(argv, FSCK_TIMEOUT_MS);
    if (rc == 0 || rc == 1) {
        hs_log(HS_LOG_INFO, "boot S5.1: %s %s", check.what,
               rc == 0 ? "is clean" : "was repaired");
        return 0;
    }
    if (rc < 0) {
        hs_log(HS_LOG_ERR, "boot S5.1: cannot run %s: %s", tool,
               strerror(-rc));
        return rc;
    }
    hs_log(HS_LOG_ERR, "boot S5.1: %s exited %d; the root needs a person",
           tool, rc);
    return -EIO;
}

static int s51_verify(struct hs_boot *b)
{
    (void)b;
    return 0;
}

const struct hs_stage hs_stage_s5_1 = { "S5.1", "fsck", true, false, s51_pre,
                                        s51_exec, s51_verify };
