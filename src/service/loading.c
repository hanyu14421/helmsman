/*
 * Loading and unloading units at run time.
 *
 * dinit's control protocol can add and remove services without restarting the
 * manager; that is the difference between a manager you can operate and one
 * you can only reboot. The same rules the boot-time loader follows apply here,
 * because both paths call hs_unit_load(): there is no "control socket accepts
 * what the file loader would reject" hole.
 *
 * Loading never starts anything. A unit that arrives over the socket is a
 * definition, not a request; the client sends `start` when it means start. This
 * matches dinit and keeps the two verbs independent, which is what makes
 * `load` + `start` retryable.
 *
 * Unloading refuses rather than surprises. A running service, a service with
 * a hard dependent, or a name another unit still references is a "no" with a
 * reason: dropping it would either orphan a child or leave dangling edges.
 */
#include "helmsman/compat.h"
#include "helmsman/file.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The tally, not the stored items: past HS_DIAG_MAX a diagnostic is counted and
 * dropped, and an error that arrives after the table is full of warnings is
 * exactly the one a scan of items[] cannot see. A unit with 32 warnings and one
 * error got loaded that way. */
static bool has_error(const struct hs_diag_list *diags)
{
    return diags->errors > 0;
}

/* Warnings a successful load must still say out loud.
 *
 * The boot path used to log only the first error of a file it refused, so every
 * WARN the loader and the kind rules produce -- "key repeated, the last value
 * wins", "UMask= has no effect", "WatchdogSec= has no effect", "Restart=always
 * on Type=oneshot" before it became an error -- was invisible unless somebody
 * ran helmsman-check by hand. A warning nobody sees is a warning that does not
 * exist; this is the channel that makes it exist. */
static void log_warnings(const char *name, const struct hs_diag_list *diags)
{
    size_t i;

    for (i = 0; i < diags->count; i++) {
        const struct hs_diag *d = &diags->items[i];

        if (d->severity != HS_DIAG_WARN)
            continue;
        if (d->lineno == 0)
            hs_log(HS_LOG_WARN, "unit %s: %s", name, d->message);
        else
            hs_log(HS_LOG_WARN, "unit %s:%u: %s", name, d->lineno, d->message);
    }
}

/* One diagnostic list's first error, for a caller that speaks in one line. */
static void first_error(const struct hs_diag_list *diags, char *err, size_t cap)
{
    size_t i;
    int n;

    if (!err || cap == 0)
        return;
    for (i = 0; i < diags->count; i++) {
        if (diags->items[i].severity == HS_DIAG_ERROR) {
            const struct hs_diag *d = &diags->items[i];

            /* The cross-key verdicts -- "Restart=always on Type=oneshot" --
             * are decided after the file is read and have no line of their
             * own. "line 0:" claimed they did. The hint travels with the
             * message: it is where the alternative is spelled, and a reply
             * that drops it sends the reader to a second tool for it. */
            if (d->lineno == 0)
                n = snprintf(err, cap, "%s", d->message);
            else
                n = snprintf(err, cap, "line %u: %s", d->lineno, d->message);
            if (n > 0 && (size_t)n < cap && d->hint[0] != '\0')
                (void)snprintf(err + n, cap - (size_t)n, " (%s)", d->hint);
            return;
        }
    }
    (void)snprintf(err, cap, "rejected");
}

/* Accept=yes hands each connection over as fd 0, so an instance never opens
 * the file its StandardInput= names. Only a template can be started that way
 * (the socket loader insists Service= be one), which is why the warning sits
 * on the template at load time: the file is not wrong for a manually started
 * instance, so an error would refuse a unit that is right half the time. */
static void note_template_stdin(const char *name,
                                const struct hs_service_config *cfg,
                                struct hs_diag_list *diags)
{
    if (!hs_unit_name_is_template(name) ||
        cfg->stdin_type != HS_STDIN_FILE)
        return;
    hs_diag_add(diags, 0, HS_DIAG_WARN,
                "StandardInput=file: is ignored by Accept=yes instances: the "
                "connection is their stdin",
                "a manually started instance still reads the file");
}

/*
 * "foo@.service" is not a unit: it is the shape every `foo@<id>.service` is
 * made from. Loading it into the service table would create something that can
 * be started, reported and counted as a unit while having no program of its
 * own; keeping it here means the only way to run one is for a socket to accept
 * a connection, which is the only thing a template is for.
 */
static int add_template(struct hs_supervisor *sup, const char *name,
                        struct hs_service_config *cfg, char *err, size_t cap)
{
    struct hs_template *slot = NULL;
    size_t i;

    if (cfg->kind != HS_UNIT_SERVICE) {
        if (err)
            (void)snprintf(err, cap, "a template must be a .service unit");
        hs_service_config_free(cfg);
        return -EINVAL;
    }
    for (i = 0; i < sup->ntemplates; i++) {
        if (strcmp(sup->templates[i].name, name) == 0) {
            /* A reload of the same file replaces the stamp; instances already
             * running keep the config they were cloned from. */
            hs_service_config_free(&sup->templates[i].cfg);
            sup->templates[i].cfg = *cfg;
            return 0;
        }
    }
    if (sup->ntemplates >= HS_SUPERVISOR_MAX_TEMPLATES) {
        if (err)
            (void)snprintf(err, cap, "too many templates");
        hs_service_config_free(cfg);
        return -ENOSPC;
    }
    slot = &sup->templates[sup->ntemplates++];
    (void)snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->cfg = *cfg;
    hs_log(HS_LOG_NOTICE, "template %s: loaded", name);
    return 0;
}

/* Drop a template from the table. Instances keep the config they were cloned
 * from, so this never reaches into a running unit: it only means "no new ones". */
void hs_supervisor_forget_template(struct hs_supervisor *sup, const char *name)
{
    size_t i;

    if (!sup || !name)
        return;
    for (i = 0; i < sup->ntemplates; i++) {
        if (strcmp(sup->templates[i].name, name) != 0)
            continue;
        hs_service_config_free(&sup->templates[i].cfg);
        sup->ntemplates--;
        if (i != sup->ntemplates)
            sup->templates[i] = sup->templates[sup->ntemplates];
        (void)memset(&sup->templates[sup->ntemplates], 0,
                     sizeof(sup->templates[sup->ntemplates]));
        return;
    }
}

struct hs_template *hs_supervisor_find_template(struct hs_supervisor *sup,
                                                const char *name)
{
    size_t i;

    if (!sup || !name)
        return NULL;
    for (i = 0; i < sup->ntemplates; i++)
        if (strcmp(sup->templates[i].name, name) == 0)
            return &sup->templates[i];
    return NULL;
}

/*
 * A unit that names itself.
 *
 * `Conflicts=c.service` inside c.service is the commonest typo there is, and it
 * used to be dropped at DEBUG level: the start answered ok, the service ran,
 * and the one line the author cared about silently did nothing. The same shape
 * in Requires=/After=/OnFailure= means "wait for myself" or "restart myself
 * forever", which cannot mean anything either. It is an error here, where the
 * file name is still known, rather than a puzzle in a log at three in the
 * morning.
 */
static void check_self_reference(const char *name,
                                 const struct hs_service_config *cfg,
                                 struct hs_diag_list *diags)
{
    struct {
        const char *key;
        const struct hs_strvec *vec;
    } lists[] = {
        { "Requires", &cfg->requires },   { "PartOf", &cfg->part_of },
        { "Wants", &cfg->wants },         { "Conflicts", &cfg->conflicts },
        { "OnFailure", &cfg->on_failure },{ "OnSuccess", &cfg->on_success },
        { "After", &cfg->after },         { "Before", &cfg->before },
    };
    size_t i;

    for (i = 0; i < sizeof(lists) / sizeof(lists[0]); i++) {
        size_t j;

        for (j = 0; j < lists[i].vec->len; j++) {
            char msg[160];

            if (strcmp(lists[i].vec->items[j], name) != 0)
                continue;
            (void)snprintf(msg, sizeof(msg),
                           "%s= names the unit itself: %s", lists[i].key, name);
            hs_diag_add(diags, 0, HS_DIAG_ERROR, msg, NULL);
        }
    }
}

int hs_supervisor_load_text(struct hs_supervisor *sup, const char *name,
                            const char *text, size_t len,
                            struct hs_diag_list *diags, char *err, size_t cap)
{
    struct hs_service_config cfg;
    struct hs_service *svc;
    int rc;

    if (!sup || !name || !text)
        return -EINVAL;
    if (hs_supervisor_find(sup, name)) {
        if (err)
            (void)snprintf(err, cap, "already loaded");
        return -EEXIST;
    }

    hs_service_config_init(&cfg);
    rc = hs_unit_load_kind(text, len, &cfg, hs_unit_kind_of_name(name), diags);
    if (rc == 0)
        hs_unit_check_mount_name(&cfg, name, diags);
    if (rc == 0)
        note_template_stdin(name, &cfg, diags);
    if (rc == 0)
        check_self_reference(name, &cfg, diags);
    if (rc == 0 && has_error(diags))
        rc = -EINVAL;
    if (rc != 0) {
        first_error(diags, err, cap);
        hs_service_config_free(&cfg);
        return rc < 0 ? rc : -EINVAL;
    }

    log_warnings(name, diags);
    if (hs_unit_name_is_template(name))
        return add_template(sup, name, &cfg, err, cap);

    svc = hs_service_create(sup, name);
    if (!svc) {
        if (err)
            (void)snprintf(err, cap, "too many units");
        hs_service_config_free(&cfg);
        return -ENOSPC;
    }
    svc->cfg = cfg; /* ownership moves into the service */
    /* Names may now resolve differently for everyone: a late unit can be the
     * missing requirement of one loaded earlier. Not in the middle of a scan
     * though -- there the table is half read by construction, and each of
     * these passes would report every neighbour that is still on the list as
     * "not defined". The scan links once, at the end (hs_supervisor_load_dirs). */
    if (!sup->loading) {
        (void)hs_supervisor_link_deps(sup);
        /* A start that was parked behind this very unit may now be able to go. */
        hs_deps_notify(sup);
    }
    return 0;
}

int hs_supervisor_load_file(struct hs_supervisor *sup, const char *path,
                            struct hs_diag_list *diags, char *err, size_t cap)
{
    char name[HS_SERVICE_NAME_MAX];
    char *text;
    size_t len = 0;
    int rc;

    if (!sup || !path)
        return -EINVAL;
    text = hs_file_read(path, 1024 * 1024, &len);
    if (!text) {
        if (err)
            (void)snprintf(err, cap, "cannot read %s", path);
        return -errno;
    }
    hs_unit_name_from_path(path, name, sizeof(name));
    rc = hs_supervisor_load_text(sup, name, text, len, diags, err, cap);
    free(text);
    return rc;
}

/*
 * Replace a service's configuration from a file, keeping the service object.
 *
 * Only legal while nothing is running: the config is what a running child was
 * started from, and swapping it underneath would make `status` describe a
 * process that never existed. A parse error keeps the old config, so a half
 * written file cannot leave the manager with a service it cannot describe.
 */
int hs_supervisor_replace_file(struct hs_supervisor *sup, struct hs_service *svc,
                               const char *path, struct hs_diag_list *diags,
                               char *err, size_t cap)
{
    struct hs_service_config cfg;
    char *text;
    size_t len = 0;
    int rc;

    if (!sup || !svc || !path)
        return -EINVAL;
    text = hs_file_read(path, 1024 * 1024, &len);
    if (!text) {
        if (err)
            (void)snprintf(err, cap, "cannot read %s", path);
        return -errno;
    }
    hs_service_config_init(&cfg);
    rc = hs_unit_load_kind(text, len, &cfg, hs_unit_kind_of_name(svc->name),
                           diags);
    free(text);
    if (rc == 0)
        note_template_stdin(svc->name, &cfg, diags);
    if (rc == 0 && has_error(diags))
        rc = -EINVAL;
    if (rc != 0) {
        first_error(diags, err, cap);
        hs_service_config_free(&cfg);
        return rc < 0 ? rc : -EINVAL;
    }
    hs_service_config_free(&svc->cfg);
    svc->cfg = cfg;
    /* The old pointer arrays name services by position; they are rebuilt by
     * the caller's link pass, which every caller runs right after this. */
    svc->nreq = 0;
    svc->nmil = 0;
    svc->nwant = 0;
    svc->dep_missing = false;
    hs_log(HS_LOG_NOTICE, "service %s: configuration reloaded", svc->name);
    return 0;
}

/* True when any other service still names `svc` in a dependency field. */
static bool referenced_by_other(const struct hs_supervisor *sup,
                                const struct hs_service *svc)
{
    size_t i;
    size_t j;

    for (i = 0; i < sup->count; i++) {
        const struct hs_service *other = sup->services[i];

        if (other == svc)
            continue;
        for (j = 0; j < other->nreq; j++)
            if (other->req[j] == svc)
                return true;
        for (j = 0; j < other->nmil; j++)
            if (other->mil[j] == svc)
                return true;
        for (j = 0; j < other->nwant; j++)
            if (other->want[j] == svc)
                return true;
    }
    return false;
}

/*
 * "Nothing of this generation is still running" -- and every child counts, not
 * just the service's own process. A stopped unit can still own an ExecStartPre=,
 * an ExecStartPost=, an ExecStop= or an ExecStopPost= child, and swapping its
 * config underneath one of them would have that child reaped against a list it
 * was not started from.
 */
bool hs_service_is_quiescent(const struct hs_service *svc)
{
    return svc->rt.state == HS_SVC_STOPPED && svc->pid <= 0 &&
           svc->stop_pid <= 0 && svc->pre_pid <= 0 &&
           svc->start_post_pid <= 0 && svc->stop_post_pid <= 0 &&
           svc->reload_pid <= 0 &&
           !svc->start_pending && !svc->waiting_deps &&
           !svc->waiting_conflicts &&
           !svc->restart_timer && !svc->deadline;
}

int hs_supervisor_unload(struct hs_supervisor *sup, const char *name,
                         char *err, size_t cap)
{
    struct hs_service *svc;

    if (!sup || !name)
        return -EINVAL;
    svc = hs_supervisor_find(sup, name);
    if (!svc) {
        /* A template is not a service, so the lookup above never sees one:
         * `load foo@.service` succeeded and `unload foo@.service` said "no such
         * unit", which left no way at all to retract a template short of a
         * restart. */
        if (hs_unit_name_is_template(name) &&
            hs_supervisor_find_template(sup, name)) {
            hs_supervisor_forget_template(sup, name);
            hs_log(HS_LOG_NOTICE, "template %s: unloaded", name);
            return 0;
        }
        if (err)
            (void)snprintf(err, cap, "no such unit");
        return -ENOENT;
    }
    if (!hs_service_is_quiescent(svc)) {
        if (err)
            (void)snprintf(err, cap, "still active");
        return -EBUSY;
    }
    if (svc->nrdep > 0 || referenced_by_other(sup, svc)) {
        if (err)
            (void)snprintf(err, cap, "still required by another unit");
        return -EBUSY;
    }

    hs_log(HS_LOG_NOTICE, "service %s: unloaded", svc->name);
    hs_supervisor_forget(sup, svc);
    /* The name may come back with a different shape; nothing may keep a
     * pointer to the old edges. The linking is not optional even in the middle
     * of a rescan: forget() frees the service and leaves every edge that named
     * it pointing at freed memory, so the table is not walkable until the graph
     * is rebuilt from the configurations. Only the notify waits -- going
     * through the parked starts on a table that is half re-read is how a
     * rescan starts something the rescan itself is about to change. The
     * rescan notifies once, at the end. */
    (void)hs_supervisor_link_deps(sup);
    if (!sup->loading)
        hs_deps_notify(sup);
    return 0;
}
