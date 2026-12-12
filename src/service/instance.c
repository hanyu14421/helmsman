/*
 * Instances: one unit per accepted connection.
 *
 * Accept=yes is a different execution model, and the difference is here. With
 * Accept=no the listener is an inheritance and a connection is a reason to
 * start the one service; with Accept=yes the connection *is* a unit -- it has
 * a name, a state, a pid and an end of its own, and the listener only decides
 * when a new one is born.
 *
 * An instance is cloned from its template, never aliased to it: the template
 * is a file that may be reloaded while ten instances are running, and a shared
 * string would make that reload reach into every one of them.
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Monotonic, never reused: `foo@1.service` that once ran is a fact, and a
 * later connection must not inherit its record by being handed its name. */
static unsigned long next_instance_id = 1;

size_t hs_supervisor_active_instances(const struct hs_supervisor *sup,
                                      const char *tmpl_name)
{
    char tmpl[HS_SERVICE_NAME_MAX];
    size_t i;
    size_t n = 0;

    if (!sup || !tmpl_name)
        return 0;
    for (i = 0; i < sup->count; i++) {
        const struct hs_service *svc = sup->services[i];

        if (!svc->is_instance)
            continue;
        if (!hs_unit_template_of_instance(svc->name, tmpl, sizeof(tmpl)))
            continue;
        if (strcmp(tmpl, tmpl_name) != 0)
            continue;
        if (!hs_service_is_quiescent(svc))
            n++;
    }
    return n;
}

/* The table is a fixed array, and a machine that accepts connections for a
 * month must not run out of it. A finished instance is a record, not a
 * resource: its slot can go to the next connection. Nothing in flight is ever
 * recycled -- quiescent means the state machine, every auxiliary child and
 * both timers have nothing left to say. */
static bool make_room(struct hs_supervisor *sup)
{
    size_t i;

    for (i = 0; i < sup->count; i++) {
        struct hs_service *old = sup->services[i];

        if (old->is_instance && hs_service_is_quiescent(old)) {
            hs_supervisor_forget(sup, old);
            return true;
        }
    }
    return false;
}

struct hs_service *hs_supervisor_instantiate(struct hs_supervisor *sup,
                                             const char *tmpl_name,
                                             int conn_fd)
{
    struct hs_template *tmpl = hs_supervisor_find_template(sup, tmpl_name);
    struct hs_service *svc;
    char name[HS_SERVICE_NAME_MAX];

    if (!tmpl) {
        hs_log(HS_LOG_WARN, "socket: no template %s to instantiate",
               tmpl_name);
        return NULL;
    }
    do {
        if (!hs_unit_instance_name(tmpl_name, next_instance_id++, name,
                                   sizeof(name))) {
            hs_log(HS_LOG_ERR, "template %s: its instance name does not fit",
                   tmpl_name);
            return NULL;
        }
    } while (hs_supervisor_find(sup, name) != NULL);

    svc = hs_service_create(sup, name);
    if (!svc) {
        (void)make_room(sup);
        svc = hs_service_create(sup, name);
    }
    if (!svc) {
        hs_log(HS_LOG_ERR,
               "template %s: no room for %s -- every slot holds a unit that "
               "is still running", tmpl_name, name);
        return NULL;
    }
    hs_service_config_free(&svc->cfg);
    if (hs_service_config_clone(&svc->cfg, &tmpl->cfg) != 0) {
        hs_supervisor_forget(sup, svc);
        return NULL;
    }
    /* An instance is never a boot service: it starts because somebody
     * connected, and a restart policy is about a service that was meant to be
     * up, not about a conversation somebody abandoned. */
    svc->cfg.auto_start = false;
    svc->is_instance = true;
    svc->conn_fd = conn_fd;
    hs_log(HS_LOG_INFO, "template %s: %s for one connection", tmpl_name, name);
    if (hs_supervisor_start(sup, svc) != 0) {
        hs_log(HS_LOG_WARN, "%s: could not start", name);
        if (svc->conn_fd >= 0) {
            (void)close(svc->conn_fd);
            svc->conn_fd = -1;
        }
    }
    return svc;
}
