/*
 * The rules that follow from a unit's suffix: a socket listens, a timer
 * triggers, a service runs. They live apart from the parser because they are
 * about meaning, not syntax, and because load.c sits at the line limit.
 */
#include "helmsman/calendar.h"
#include "helmsman/compat.h"
#include "helmsman/install.h"
#include "helmsman/unit.h"

#include <stdint.h>
#include <string.h>

/* A name where a unit name is wanted: not a path, not blank, not longer than
 * the loader will ever look up. The suffix rules below still decide the kind;
 * this only rejects what could never resolve. */
static bool plausible_name(const char *name)
{
    size_t i;

    if (!name || !name[0] || strlen(name) >= HS_UNIT_NAME_MAX)
        return false;
    for (i = 0; name[i]; i++) {
        if (name[i] == '/' || name[i] == ' ' || name[i] == '\t')
            return false;
    }
    return true;
}

/* `x.timer`, not `.timer` and not `xtimer`: a suffix needs a name in front. */
static bool ends_with_kind(const char *name, const char *suffix)
{
    size_t n = strlen(name);
    size_t s = strlen(suffix);

    return n > s && strcmp(name + n - s, suffix) == 0;
}

void hs_unit_check_kind(const struct hs_service_config *cfg,
                        struct hs_diag_list *diags)
{
    bool listens = cfg->listen_stream.len > 0 ||
                   cfg->listen_datagram.len > 0;
    bool triggers = cfg->on_boot_ms != UINT64_MAX ||
                    cfg->on_active_ms != UINT64_MAX ||
                    cfg->on_unit_active_ms != UINT64_MAX ||
                    cfg->on_unit_inactive_ms != UINT64_MAX ||
                    cfg->on_calendar.len > 0;

    if (cfg->kind == HS_UNIT_TIMER) {
        if (cfg->exec_start && cfg->exec_start[0])
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "a timer runs nothing: ExecStart= goes in the service",
                        NULL);
        if (cfg->socket_seen)
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "[Socket] keys belong in a .socket unit, not a timer",
                        NULL);
        if (!triggers)
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "a timer needs at least one trigger", NULL);
        /* `Unit=` with nothing after it is already "unset" by the loader, so
         * only a name that names the wrong kind of thing is left to reject. */
        if (cfg->unit && cfg->unit[0] && !plausible_name(cfg->unit))
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "Unit= must be a unit name, not a path", NULL);
        else if (cfg->unit && cfg->unit[0] &&
                 (ends_with_kind(cfg->unit, ".timer") ||
                  ends_with_kind(cfg->unit, ".socket")))
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "Unit= must name a service: a timer starts a "
                        "program, not another trigger",
                        NULL);
        {
            size_t i;

            for (i = 0; i < cfg->on_calendar.len; i++) {
                if (!hs_calendar_ok(cfg->on_calendar.items[i]))
                    hs_diag_add(diags, 0, HS_DIAG_ERROR,
                                "OnCalendar= does not parse", NULL);
            }
        }
        return;
    }
    if (triggers)
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "OnCalendar= and On*Sec= belong in a .timer unit", NULL);
    if (cfg->kind == HS_UNIT_SOCKET) {
        if (cfg->exec_start && cfg->exec_start[0])
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "a socket unit runs nothing: ExecStart= belongs in the "
                        ".service it starts", NULL);
        if (!listens)
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "a socket unit needs ListenStream= or ListenDatagram=",
                        NULL);
        if (cfg->service && cfg->service[0] && !plausible_name(cfg->service))
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "Service= must be a unit name, not a path", NULL);
        else if (cfg->service && cfg->service[0] &&
                 (ends_with_kind(cfg->service, ".socket") ||
                  ends_with_kind(cfg->service, ".timer")))
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "Service= must name a service: a socket starts a "
                        "program, not another trigger",
                        NULL);
    } else if (cfg->socket_seen) {
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "[Socket] keys belong in a .socket unit, not a .service",
                    NULL);
    }
}
