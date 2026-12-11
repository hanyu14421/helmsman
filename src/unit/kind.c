/*
 * The rules that follow from a unit's suffix: a socket listens, a timer
 * triggers, a service runs. They live apart from the parser because they are
 * about meaning, not syntax, and because load.c sits at the line limit.
 */
#include "helmsman/calendar.h"
#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include <stdint.h>
#include <string.h>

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
        if (listens)
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "ListenStream= belongs in a .socket unit, not a timer",
                        NULL);
        if (!triggers)
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "a timer needs at least one trigger", NULL);
        /* `Unit=` with nothing after it is already "unset" by the loader, so
         * only a name that names the wrong kind of thing is left to reject. */
        if (cfg->unit && cfg->unit[0]) {
            size_t len = strlen(cfg->unit);
            const char *t = ".timer";
            const char *s = ".socket";

            if ((len > 6 && strcmp(cfg->unit + len - 6, t) == 0) ||
                (len > 7 && strcmp(cfg->unit + len - 7, s) == 0))
                hs_diag_add(diags, 0, HS_DIAG_ERROR,
                            "Unit= must name a service: a timer starts a "
                            "program, not another trigger",
                            NULL);
        }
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
                        ".service of the same name", NULL);
        if (!listens)
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "a socket unit needs ListenStream= or ListenDatagram=",
                        NULL);
    } else if (listens) {
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "ListenStream= belongs in a .socket unit, not a .service",
                    NULL);
    }
}
