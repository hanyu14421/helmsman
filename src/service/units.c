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
#include "helmsman/strerror.h"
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

/* One round can add at least one unit and the table holds
 * HS_SUPERVISOR_MAX_SERVICES, so this many rounds is a bound nothing legitimate
 * can reach. It is not a limit to be tuned: a closure that is still growing
 * here is a closure that cannot converge, and it says so instead of stopping. */
#define HS_PULL_IN_ROUNDS (HS_SUPERVISOR_MAX_SERVICES + 1u)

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

/* A path is not a unit name; the unit that satisfies it is the one whose name
 * spells the path (DESIGN 7.5, and the same translation RequiresMountsFor=
 * already does at link time). One read per path -- the unescaped path never
 * appears on disk as a unit. */
static void pull_in_path(struct hs_supervisor *sup,
                         const struct hs_unit_dirs *dirs, const char *path)
{
    char esc[HS_UNIT_NAME_MAX];
    char name[HS_UNIT_NAME_MAX + 8];

    if (path[0] != '/')
        return;
    if (!hs_unit_name_escape(path, esc, sizeof(esc)))
        return;
    (void)snprintf(name, sizeof(name), "%s.mount", esc);
    (void)hs_supervisor_pull_in(sup, dirs, name);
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

/* Every reference one configuration names, read into the table. Returns the
 * number of units this call added.
 *
 * It takes a configuration, not a service, because a template has one too:
 * `worker@.service` with `Requires=database.service` is a statement about
 * every instance that will ever exist, and the instance is cloned at accept
 * time -- long after this walk ran. Following only the service table left the
 * template's dependency unloaded, so the first connection instantiated a unit
 * whose requirement was sitting on disk and was reported missing. */
static size_t pull_in_cfg(struct hs_supervisor *sup,
                          const struct hs_unit_dirs *dirs,
                          const struct hs_service_config *cfg)
{
    size_t before = hs_supervisor_service_count(sup);
    size_t k;

    pull_in_vec(sup, dirs, &cfg->requires);
    pull_in_vec(sup, dirs, &cfg->binds_to);
    pull_in_vec(sup, dirs, &cfg->part_of);
    pull_in_vec(sup, dirs, &cfg->wants);
    pull_in_vec(sup, dirs, &cfg->conflicts);
    pull_in_vec(sup, dirs, &cfg->on_failure);
    pull_in_vec(sup, dirs, &cfg->on_success);
    pull_in_vec(sup, dirs, &cfg->after);
    pull_in_vec(sup, dirs, &cfg->before);
    /* The milestone edge is a gate like Requires=, and it was the one kind of
     * gate this walk did not read: a Depends-ms= target that is on disk but
     * unloaded made the dependent fail for a missing requirement that was
     * sitting right there. */
    pull_in_vec(sup, dirs, &cfg->depends_ms);
    /* Three references that are spelled as a field rather than a list, and
     * each one is the only reason its target would ever be needed: a chain's
     * successor, the service a socket activates, the unit a timer fires. */
    if (cfg->chain_to)
        (void)hs_supervisor_pull_in(sup, dirs, cfg->chain_to);
    if (cfg->service)
        (void)hs_supervisor_pull_in(sup, dirs, cfg->service);
    if (cfg->unit)
        (void)hs_supervisor_pull_in(sup, dirs, cfg->unit);
    /* Paths last: needed only when a mount unit was written by hand for a path
     * some service names, which is exactly the case this walk is for. */
    for (k = 0; k < cfg->requires_mounts_for.len; k++)
        pull_in_path(sup, dirs, cfg->requires_mounts_for.items[k]);
    /* Counted by the table, not by pull_in()'s return value: pull_in() answers
     * with the unit whether it read it or found it, and a "growth" that is
     * really "already here" would keep the loop running to its ceiling and then
     * report a closure that never converged. */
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
        size_t ntmpl = sup->ntemplates;
        size_t i;
        size_t grew = 0;

        /* Only the units that were here when the round began: one this round
         * loads gets its own turn in the next one, which is how a chain is
         * walked one link at a time instead of mid-iteration. */
        for (i = 0; i < seen; i++) {
            const struct hs_service *svc = hs_supervisor_service_at(sup, i);

            if (!svc)
                continue;
            grew += pull_in_cfg(sup, dirs, &svc->cfg);
        }
        /* Templates are in the walk now, and at the same level as services:
         * an instance does not exist yet when the socket is started, so this
         * walk is the last moment at which the template's references can still
         * be read without a connection arriving to cause it. */
        for (i = 0; i < ntmpl && i < HS_SUPERVISOR_MAX_TEMPLATES; i++)
            grew += pull_in_cfg(sup, dirs, &sup->templates[i].cfg);
        added += grew;
        if (grew == 0)
            break;
    }
    if (round >= HS_PULL_IN_ROUNDS)
        hs_log(HS_LOG_ERR,
               "unit loading: the name closure did not converge after %u rounds; "
               "some references were not followed", HS_PULL_IN_ROUNDS);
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

/* The mask is a fact about the disk, and a loaded unit has to be told about it:
 * a unit in the table is never looked up on disk again, so without this pass the
 * only way to mask something was to have it masked at boot. Runs before
 * drop_vanished(), which cannot remove a masked unit a dependent still pins. */
static void mark_masked(struct hs_supervisor *sup,
                        const struct hs_unit_dirs *dirs)
{
    size_t count = hs_supervisor_service_count(sup);
    size_t i;

    for (i = 0; i < count; i++) {
        struct hs_service *svc = hs_supervisor_service_at(sup, i);
        char path[512];

        if (!svc || !svc->from_dirs)
            continue;
        svc->masked = hs_unit_resolve(dirs, svc->name, path, sizeof(path)) == 0 &&
                      hs_unit_masked_path(path);
    }
}

/* Templates live outside the service table, so drop_vanished() -- which walks
 * services -- never saw them: deleting or masking foo@.service left a template
 * that went on producing instances from a file that no longer says that. */
static void drop_vanished_templates(struct hs_supervisor *sup,
                                    const struct hs_unit_dirs *dirs)
{
    size_t i = 0;

    while (i < sup->ntemplates) {
        const char *name = sup->templates[i].name;
        char path[512];
        bool present = hs_unit_resolve(dirs, name, path, sizeof(path)) == 0 &&
                       !hs_unit_masked_path(path);

        if (present) {
            i++;
            continue;
        }
        hs_log(HS_LOG_NOTICE, "template %s: gone from disk, unloaded", name);
        hs_supervisor_forget_template(sup, name);
    }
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
    /* "Still required" is a verdict about the graph as it was a moment ago,
     * and the table is walked in load order while the requirement edges may
     * point either way. a requires b requires c, all three files deleted, is
     * enough to defeat any fixed number of passes: the first removes c and is
     * refused on a and b, the second removes b and is refused on a, and a is
     * still there with nothing on disk to explain it. So the answer is not a
     * third pass -- it is "keep asking while asking gets somewhere": every
     * round re-asks everything refused only because of a reference, and a
     * round that removes nothing is the end of it. Each round that removes
     * something shrinks the table, so this terminates on its own, and the
     * depth of the chain never has to be guessed. */
    struct hs_strvec batch = gone; /* the collection's ownership moves here */

    while (batch.len) {
        struct hs_strvec again = { NULL, 0 };
        size_t progress = 0;

        for (i = 0; i < batch.len; i++) {
            char why[128];

            if (hs_supervisor_unload(sup, batch.items[i], why,
                                     sizeof(why)) == 0) {
                removed++;
                progress++;
                continue;
            }
            if (strcmp(why, "still required by another unit") == 0 &&
                hs_strvec_push_dup(&again, batch.items[i]) == 0)
                continue;
            hs_log(HS_LOG_WARN, "service %s: kept: %s", batch.items[i], why);
        }
        hs_strvec_clear(&batch);
        if (progress == 0) {
            /* A whole round with nothing removed: what is left really is
             * required by something that is still here, and saying so once per
             * unit is more useful than saying it once per round. */
            for (i = 0; i < again.len; i++)
                hs_log(HS_LOG_WARN,
                       "service %s: kept: still required by another unit",
                       again.items[i]);
            hs_strvec_clear(&again);
            break;
        }
        batch = again;
    }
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
    int scan;

    if (!sup || !dirs)
        return -EINVAL;
    scan = hs_unit_scan(dirs, &names);
    if (scan != 0) {
        /* Also to the log, not only to the caller: a machine that came up with
         * half a unit table has to say so somewhere that outlives the client
         * that asked. */
        char scan_why[128];

        hs_log(HS_LOG_ERR, "cannot scan unit directories: %s",
               hs_strerror(-scan, scan_why, sizeof(scan_why)));
        if (err)
            (void)snprintf(err, cap, "cannot scan unit directories");
        return -EINVAL;
    }
    /* Same rule as a first scan: the table is being rewritten entry by entry,
     * so the link pass waits until the whole scan has had its say. */
    sup->loading = true;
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
            bool known_template = hs_supervisor_find_template(sup, name) != NULL;

            if (hs_supervisor_load_file(sup, path, &diags, why, sizeof(why)) == 0) {
                svc = hs_supervisor_find(sup, name);
                if (svc) {
                    svc->from_dirs = true;
                } else if (known_template) {
                    /* A template that was already here: the file changed, the
                     * table was replaced in place. Counting it as "new" said a
                     * reload had added something it had only rewritten. */
                    updated++;
                    continue;
                }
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
    mark_masked(sup, dirs);
    removed = drop_vanished(sup, dirs, &names);
    drop_vanished_templates(sup, dirs);
    (void)hs_supervisor_pull_in_refs(sup, dirs);
    apply_wants_links(sup, dirs);
    sup->loading = false;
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
    int scan;

    if (!sup || !dirs)
        return -EINVAL;
    scan = hs_unit_scan(dirs, &names);
    if (scan != 0) {
        /* Also to the log, not only to the caller: a machine that came up with
         * half a unit table has to say so somewhere that outlives the client
         * that asked. */
        char scan_why[128];

        hs_log(HS_LOG_ERR, "cannot scan unit directories: %s",
               hs_strerror(-scan, scan_why, sizeof(scan_why)));
        if (err)
            (void)snprintf(err, cap, "cannot scan unit directories");
        return -EINVAL;
    }
    /* From here to the link pass the table is being filled: see `loading`. */
    sup->loading = true;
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
    sup->loading = false;
    (void)hs_supervisor_link_deps(sup);
    hs_deps_notify(sup);

    if (err)
        (void)snprintf(err, cap, "%zu loaded, %zu masked, %zu rejected", loaded,
                       masked, failed);
    hs_strvec_clear(&names);
    return 0;
}
