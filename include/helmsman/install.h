/*
 * Installing units: where unit files live, and what `enable`, `disable`,
 * `mask` and `unmask` mean.
 *
 * Two directories, as in systemd: /etc/helmsman is the administrator's, and
 * /usr/lib/helmsman belongs to packages. When both hold a file of the same
 * name, the one in /etc wins -- that single rule is what makes `mask` possible
 * without touching the file a package installed.
 *
 * `enable` does not edit the unit. It creates a link in `<something>.wants/`,
 * and the boot loader reads that directory as a Wants= entry. Enable's effect
 * therefore lives in exactly one place, and a human can verify it with `ls`.
 */
#ifndef HELMSMAN_INSTALL_H
#define HELMSMAN_INSTALL_H

#include "helmsman/compat.h"
#include "helmsman/unit.h"

#define HS_UNIT_DIR_ETC "/etc/helmsman"
#define HS_UNIT_DIR_LIB "/usr/lib/helmsman"
#define HS_MASK_TARGET "/dev/null"
#define HS_UNIT_SUFFIX ".service"
#define HS_UNIT_SUFFIX_SOCKET ".socket"
#define HS_UNIT_SUFFIX_TIMER ".timer"
/* Two suffixes, one kind: a .swap unit is a .mount unit whose what= is the
 * thing to swapon, not a fifth kind of unit to implement twice. */
#define HS_UNIT_SUFFIX_MOUNT ".mount"
#define HS_UNIT_SUFFIX_SWAP ".swap"
#define HS_WANTS_SUFFIX ".wants"
#define HS_UNIT_NAME_MAX 128

struct hs_unit_dirs {
    const char *etc;
    const char *lib;
};

void hs_unit_dirs_default(struct hs_unit_dirs *dirs);

/* "foo" becomes "foo.service"; a name with a '/' or an empty one is refused
 * (returns false). The suffix is added only when it is missing. */
bool hs_unit_name_normalize(const char *name, char *buf, size_t cap);

/* Full path of the unit's file, /etc first then /usr/lib. 0 or -ENOENT. */
int hs_unit_resolve(const struct hs_unit_dirs *dirs, const char *name,
                    char *path, size_t cap);

/* True when `path` is a symlink to /dev/null, i.e. the unit is masked. */
bool hs_unit_masked_path(const char *path);

/* Every *.service name in the two directories, /etc shadowing /usr/lib,
 * deduplicated and sorted. The caller owns `out` (hs_strvec_clear). */
int hs_unit_scan(const struct hs_unit_dirs *dirs, struct hs_strvec *out);

/* Names linked in `<dir>/<name>.wants/`, from both directories. These are the
 * enable links the loader turns into Wants= entries. Sorted. */
int hs_unit_wants_links(const struct hs_unit_dirs *dirs, const char *name,
                        struct hs_strvec *out);

/*
 * The four install verbs. `msg` receives one line describing what happened
 * ("2 links created", "already masked"), on success and on refusal alike.
 * Return 0 on success, or a negative errno with `msg` filled in.
 */
int hs_unit_enable(const struct hs_unit_dirs *dirs, const char *name,
                   const struct hs_strvec *wanted_by, char *msg, size_t cap);
int hs_unit_disable(const struct hs_unit_dirs *dirs, const char *name,
                    char *msg, size_t cap);
int hs_unit_mask(const struct hs_unit_dirs *dirs, const char *name,
                 char *msg, size_t cap);
int hs_unit_unmask(const struct hs_unit_dirs *dirs, const char *name,
                   char *msg, size_t cap);

/* "enabled", "disabled", "masked" -- what a status line may report. */
void hs_unit_install_state(const struct hs_unit_dirs *dirs, const char *name,
                           char *buf, size_t cap);

#endif /* HELMSMAN_INSTALL_H */
