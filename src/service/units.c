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

/* How many rounds "read what the new units name" may take. A chain longer than
 * this is truncated in silence, which is the price of a rule that terminates
 * on its own rather than a limit anyone is expected to reach. */
#define HS_PULL_IN_ROUNDS 16u

struct hs_service *hs_supervisor_pull_in(struct hs_supervisor *sup,
                                         const struct hs_unit_dirs *dirs,
                                         const char *name)
{
    struct hs_diag_list diags;
    struct hs_service *svc;
    char path[512];
    char why[192];

    if (!sup || !dirs || !name || name[0] == '\0')
        return NULL;
    svc = hs_supervisor_find(sup, name);
    if (svc)
        return svc;
    /* Not loaded yet is not the same as not there. dinit's answer to a name it
     * has not read is to read it; this is that read, in the one place that
     * knows the unit directories. */
    if (hs_unit_resolve(dirs, name, path, sizeof(path)) != 0)
        return NULL;
    if (hs_unit_masked_path(path)) {
        /* An empty file and a mask both end in "not loaded", but only one of
         * them is the operator talking. Say which, or the name looks broken. */
        hs_log(HS_LOG_NOTICE, "unit %s: masked, not read by name", name);
        return NULL;
    }
    hs_diag_init(&diags);
    if (hs_supervisor_load_file(sup, path, &diags, why, sizeof(why)) != 0) {
        hs_log(HS_LOG_WARN, "unit %s: rejected while being loaded by name: %s",
               name, why);
        return NULL;
    }
    svc = hs_supervisor_find(sup, name);
    if (svc)
        svc->from_dirs = true;
    return svc;
}

/* Every name in `names` that is worth a file read. Returns the number of units
 * this call added, so the caller can tell "nothing new" from "one more link in
 * the chain". */
static size_t pull_in_vec(struct hs_supervisor *sup,
                          const struct hs_unit_dirs *dirs,
                          const struct hs_strvec *names)
{
    size_t before = hs_supervisor_service_count(sup);
    size_t i;

    for (i = 0; i < names->len; i++)
        (void)hs_supervisor_pull_in(sup, dirs, names->items[i]);
    return hs_supervisor_service_count(sup) - before;
}

size_t hs_supervisor_pull_in_refs(struct hs_supervisor *sup,
                                  const struct hs_unit_dirs *dirs)
{
    size_t added = 0;
    size_t round;

    if (!sup || !dirs)
        return 0;
    for (round = 0; round < HS_PULL_IN_ROUNDS; round++) {
        size_t seen = hs_supervisor_service_count(sup);
        size_t i;
        size_t grew = 0;

        /* Only the units that were here when the round began: one this round
         * loads gets its own turn in the next one, which is how a chain is
         * walked one link at a time instead of mid-iteration. */
        for (i = 0; i < seen; i++) {
            const struct hs_service *svc = hs_supervisor_service_at(sup, i);

            if (!svc)
                continue;
            grew += pull_in_vec(sup, dirs, &svc->cfg.requires);
            grew += pull_in_vec(sup, dirs, &svc->cfg.binds_to);
            grew += pull_in_vec(sup, dirs, &svc->cfg.part_of);
            grew += pull_in_vec(sup, dirs, &svc->cfg.wants);
            grew += pull_in_vec(sup, dirs, &svc->cfg.conflicts);
            grew += pull_in_vec(sup, dirs, &svc->cfg.on_failure);
            grew += pull_in_vec(sup, dirs, &svc->cfg.on_success);
            grew += pull_in_vec(sup, dirs, &svc->cfg.after);
            grew += pull_in_vec(sup, dirs, &svc->cfg.before);
        }
        added += grew;
        if (grew == 0)
            break;
    }
    return added;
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

/* True when `names` holds `name`. */
static bool listed(const struct hs_strvec *names, const char *name)
{
    size_t i;

    for (i = 0; i < names->len; i++) {
        if (strcmp(names->items[i], name) == 0)
            return true;
    }
    return false;
}

/* Unload the units that a rescan says are gone. Collected first, because
 * unloading frees the service and shifts everything behind it. */
static size_t drop_vanished(struct hs_supervisor *sup,
                            const struct hs_unit_dirs *dirs,
                            const struct hs_strvec *names)
{
    struct hs_strvec gone = { NULL, 0 };
    size_t count = hs_supervisor_service_count(sup);
    size_t removed = 0;
    size_t i;

    for (i = 0; i < count; i++) {
        struct hs_service *svc = hs_supervisor_service_at(sup, i);
        char path[512];
        bool present;

        if (!svc || !svc->from_dirs)
            continue;
        present = listed(names, svc->name) &&
                  hs_unit_resolve(dirs, svc->name, path, sizeof(path)) == 0 &&
                  !hs_unit_masked_path(path);
        if (present)
            continue;
        if (!hs_service_is_quiescent(svc)) {
            hs_log(HS_LOG_WARN,
                   "service %s: gone from disk but still active, kept", svc->name);
            continue;
        }
        if (hs_strvec_push_dup(&gone, svc->name) != 0)
            break;
    }
    for (i = 0; i < gone.len; i++) {
        char why[128];

        if (hs_supervisor_unload(sup, gone.items[i], why, sizeof(why)) == 0)
            removed++;
        else
            hs_log(HS_LOG_WARN, "service %s: kept: %s", gone.items[i], why);
    }
    hs_strvec_clear(&gone);
    return removed;
}

int hs_supervisor_reload_dirs(struct hs_supervisor *sup,
                              const struct hs_unit_dirs *dirs,
                              char *err, size_t cap)
{
    struct hs_strvec names = { NULL, 0 };
    size_t added = 0;
    size_t updated = 0;
    size_t active = 0;
    size_t failed = 0;
    size_t removed;
    size_t i;

    if (!sup || !dirs)
        return -EINVAL;
    if (hs_unit_scan(dirs, &names) != 0) {
        if (err)
            (void)snprintf(err, cap, "cannot scan unit directories");
        return -EINVAL;
    }
    for (i = 0; i < names.len; i++) {
        const char *name = names.items[i];
        struct hs_diag_list diags;
        struct hs_service *svc;
        char path[512];
        char why[192];

        if (hs_unit_resolve(dirs, name, path, sizeof(path)) != 0)
            continue;
        if (hs_unit_masked_path(path))
            continue; /* reported by drop_vanished as "gone" */
        hs_diag_init(&diags);
        svc = hs_supervisor_find(sup, name);
        if (!svc) {
            if (hs_supervisor_load_file(sup, path, &diags, why, sizeof(why)) == 0) {
                svc = hs_supervisor_find(sup, name);
                if (svc)
                    svc->from_dirs = true;
                added++;
            } else {
                hs_log(HS_LOG_WARN, "unit %s: rejected: %s", name, why);
                failed++;
            }
            continue;
        }
        if (!hs_service_is_quiescent(svc)) {
            /* Running from a config we are not going to change underneath it. */
            active++;
            continue;
        }
        if (hs_supervisor_replace_file(sup, svc, path, &diags, why,
                                       sizeof(why)) == 0) {
            svc->from_dirs = true;
            updated++;
        } else {
            hs_log(HS_LOG_WARN, "unit %s: kept the old config: %s", name, why);
            failed++;
        }
    }
    removed = drop_vanished(sup, dirs, &names);
    (void)hs_supervisor_pull_in_refs(sup, dirs);
    apply_wants_links(sup, dirs);
    (void)hs_supervisor_link_deps(sup);
    hs_deps_notify(sup);
    hs_strvec_clear(&names);

    if (active > 0)
        hs_log(HS_LOG_NOTICE,
               "reload: %zu unit(s) still active; restart them to apply changes",
               active);
    if (err)
        (void)snprintf(err, cap, "%zu new, %zu updated, %zu removed, %zu active, %zu failed",
                       added, updated, removed, active, failed);
    return 0;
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
            struct hs_service *svc = hs_supervisor_find(sup, names.items[i]);

            if (svc)
                svc->from_dirs = true;
            loaded++;
            continue;
        }
        hs_log(HS_LOG_WARN, "unit %s: rejected: %s", names.items[i], why);
        failed++;
    }

    (void)hs_supervisor_pull_in_refs(sup, dirs);
    apply_wants_links(sup, dirs);
    (void)hs_supervisor_link_deps(sup);
    hs_deps_notify(sup);

    if (err)
        (void)snprintf(err, cap, "%zu loaded, %zu masked, %zu rejected", loaded,
                       masked, failed);
    hs_strvec_clear(&names);
    return 0;
}
