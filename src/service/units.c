/*
 * Loading a whole directory of units, the way the manager does at boot.
 *
 * Two things happen here that `load <file>` does not do:
 *
 *   - Masked units are recognised. A unit file that is a symlink to /dev/null
 *     is not "broken"; it is switched off on purpose, and loading it would
 *     undo the operator's decision with a parse error.
 *
 *   - links under `<unit>.wants/` become Wants= entries. That is the whole of what
 *     `enable` buys: the link is created by the installer and read here, so the
 *     unit file itself never has to change.
 *
 * One bad unit does not stop the boot. It is logged with its file name and
 * skipped; a machine missing one service is better than a machine that starts
 * nothing because a package shipped a typo.
 */
#include "helmsman/compat.h"
#include "helmsman/install.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* True when the unit already names `other` in Wants=. */
static bool wants_has(const struct hs_service *svc, const char *other)
{
    size_t i;

    for (i = 0; i < svc->cfg.wants.len; i++) {
        if (strcmp(svc->cfg.wants.items[i], other) == 0)
            return true;
    }
    return false;
}

static void apply_wants_links(struct hs_supervisor *sup,
                              const struct hs_unit_dirs *dirs)
{
    size_t n = hs_supervisor_service_count(sup);
    size_t i;

    for (i = 0; i < n; i++) {
        struct hs_service *svc = hs_supervisor_service_at(sup, i);
        struct hs_strvec links = { NULL, 0 };
        size_t k;

        if (!svc)
            continue;
        if (hs_unit_wants_links(dirs, svc->name, &links) != 0)
            continue;
        for (k = 0; k < links.len; k++) {
            const char *target = links.items[k];

            if (!hs_supervisor_find(sup, target)) {
                /* The link is the statement "this should start with that";
                 * the target is absent, so the statement cannot be honoured.
                 * Say so, and do not invent a unit. */
                hs_log(HS_LOG_WARN,
                       "enable link %s%s/%s points at a unit that is not loaded",
                       svc->name, HS_WANTS_SUFFIX, target);
                continue;
            }
            if (wants_has(svc, target))
                continue;
            if (hs_strvec_push_dup(&svc->cfg.wants, target) != 0)
                break;
        }
        hs_strvec_clear(&links);
    }
}

int hs_supervisor_load_dirs(struct hs_supervisor *sup,
                            const struct hs_unit_dirs *dirs,
                            char *err, size_t cap)
{
    struct hs_strvec names = { NULL, 0 };
    size_t loaded = 0;
    size_t masked = 0;
    size_t failed = 0;
    size_t i;

    if (!sup || !dirs)
        return -EINVAL;
    if (hs_unit_scan(dirs, &names) != 0) {
        if (err)
            (void)snprintf(err, cap, "cannot scan unit directories");
        return -EINVAL;
    }
    for (i = 0; i < names.len; i++) {
        char path[512];
        char why[192];
        struct hs_diag_list diags;

        if (hs_unit_resolve(dirs, names.items[i], path, sizeof(path)) != 0)
            continue;
        if (hs_unit_masked_path(path)) {
            hs_log(HS_LOG_NOTICE, "unit %s is masked, not loaded",
                   names.items[i]);
            masked++;
            continue;
        }
        if (hs_supervisor_find(sup, names.items[i])) {
            /* A second scan of the same tree (or /etc shadowing /usr/lib) must
             * not count its own units as rejects. */
            continue;
        }
        hs_diag_init(&diags);
        if (hs_supervisor_load_file(sup, path, &diags, why, sizeof(why)) == 0) {
            loaded++;
            continue;
        }
        hs_log(HS_LOG_WARN, "unit %s: rejected: %s", names.items[i], why);
        failed++;
    }

    apply_wants_links(sup, dirs);
    (void)hs_supervisor_link_deps(sup);
    hs_deps_notify(sup);

    if (err)
        (void)snprintf(err, cap, "%zu loaded, %zu masked, %zu rejected", loaded,
                       masked, failed);
    hs_strvec_clear(&names);
    return 0;
}
