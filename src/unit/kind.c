/*
 * The rules that follow from a unit's suffix: a socket listens, a timer
 * triggers, a service runs. They live apart from the parser because they are
 * about meaning, not syntax, and because load.c sits at the line limit.
 */
#include "helmsman/calendar.h"
#include "helmsman/compat.h"
#include "helmsman/install.h"
#include "helmsman/rlimit.h"
#include "helmsman/tune.h"
#include "helmsman/unit.h"

#include <signal.h>
#include <stdint.h>
#include <sys/resource.h>
#include <stdio.h>
#include <string.h>
#include "helmsman/supervise.h"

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

bool hs_unit_name_is_template(const char *name)
{
    const char *at;
    const char *dot;

    if (!name || strchr(name, '/') || strchr(name, ' '))
        return false;
    at = strchr(name, '@');
    if (!at || at == name)
        return false;
    dot = strrchr(name, '.');
    if (!dot || dot != at + 1)
        return false;
    return strcmp(dot, ".service") == 0;
}

bool hs_unit_template_of_instance(const char *name, char *buf, size_t cap)
{
    const char *at;
    const char *dot;
    size_t stem;

    if (!name || !buf || cap == 0)
        return false;
    at = strchr(name, '@');
    if (!at || at == name)
        return false;
    dot = strrchr(name, '.');
    /* At least one character after '@' or this is the template itself. */
    if (!dot || dot <= at + 1 || strcmp(dot, ".service") != 0)
        return false;
    stem = (size_t)(at - name);
    if (stem + sizeof("@.service") > cap)
        return false;
    (void)snprintf(buf, cap, "%.*s@.service", (int)stem, name);
    return true;
}

bool hs_unit_instance_name(const char *tmpl, unsigned long id, char *buf,
                           size_t cap)
{
    const char *at;
    size_t stem;
    int n;

    if (!hs_unit_name_is_template(tmpl) || !buf || cap == 0)
        return false;
    at = strchr(tmpl, '@');
    stem = (size_t)(at - tmpl);
    if (stem + sizeof("@.service") >= cap)
        return false;
    n = snprintf(buf, cap, "%.*s@%lu.service", (int)stem, tmpl, id);
    return n > 0 && (size_t)n < cap;
}

void hs_unit_check_kind(const struct hs_service_config *cfg,
                        struct hs_diag_list *diags)
{
    bool listens = cfg->listen_stream.len > 0 ||
                   cfg->listen_datagram.len > 0;
    /* A mount unit is a call the manager makes, not a process: none of the
     * service/socket/timer rules below apply to it. */
    if (cfg->kind == HS_UNIT_MOUNT) {
        hs_unit_check_mount(cfg, diags);
        return;
    }
    if (cfg->sections & HS_SECTION_MOUNT)
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "[Mount] keys belong in a .mount or .swap unit, which is "
                    "named after the mount point", NULL);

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
    /* Chain-to= is the one name in [Unit] that is not an edge this loader
     * links at load time, so nothing else ever looked at it: a path there
     * became a successor the chain could never find, and the unit simply
     * stopped. */
    if (cfg->chain_to && cfg->chain_to[0] && !plausible_name(cfg->chain_to))
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "Chain-to= must be a unit name, not a path", NULL);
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
        /* Accept=yes is a different execution model: one unit per connection.
         * That needs a template to instantiate, and a stream to accept. */
        if (cfg->accept_connections) {
            if (cfg->listen_datagram.len > 0)
                hs_diag_add(diags, 0, HS_DIAG_ERROR,
                            "Accept=yes serves streams: a datagram has no "
                            "connection to hand to an instance",
                            NULL);
            if (cfg->service && cfg->service[0] &&
                !hs_unit_name_is_template(cfg->service))
                hs_diag_add(diags, 0, HS_DIAG_ERROR,
                            "Accept=yes needs a template: Service= must name "
                            "foo@.service, because every connection becomes "
                            "its own unit",
                            NULL);
        }
        if (cfg->max_connections < 0)
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "MaxConnections= cannot be negative", NULL);
        else if (cfg->max_connections > HS_SUPERVISOR_MAX_INSTANCES)
            /* The table is the real limit and it is shared with the units on
             * disk. A number above what one array can hold was accepted in
             * silence and then reached as "no room for an instance", which
             * reads like a bug rather than a limit. */
            hs_diag_add(diags, 0, HS_DIAG_WARN,
                        "MaxConnections= is above what the unit table can "
                        "hold: at most " HS_STRINGIFY(HS_SUPERVISOR_MAX_INSTANCES)
                        " instances fit, and the listener stops accepting "
                        "beyond that",
                        NULL);
    } else if (cfg->socket_seen) {
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "[Socket] keys belong in a .socket unit, not a .service",
                    NULL);
    }
    /* RestartLimit= is "give up after N", and -1 is the only negative that
     * means something ("never"). -5 used to be stored as written and then read
     * as "never" by the comparison, which is a number the author wrote and the
     * machine reinterpreted. */
    if (cfg->restart_limit < -1)
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "RestartLimit= cannot be below -1: -1 means never, any "
                    "other negative is not a count",
                    NULL);
    /* Type=forking names a process by a file the process writes, so the file
     * is not optional and its path is not a guess: a relative pid path is
     * resolved by whoever chdir()s, and the pid it holds is a claim about a
     * process the manager must be able to check. Both refusals are errors
     * rather than warnings: a forking unit without a pid file can never leave
     * STARTING honestly, and a pid file without forking would be read by
     * nobody. */
    if (cfg->type == HS_SVC_TYPE_FORKING && cfg->kind == HS_UNIT_SERVICE) {
        if (!cfg->pid_file || !cfg->pid_file[0])
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "Type=forking needs PIDFile=: the program's own exit "
                        "says the fork happened, never which process lives on",
                        "systemd's own default here is /run/<name>.pid, but a "
                        "guessed path is a path nobody writes");
        else if (cfg->pid_file[0] != '/')
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "PIDFile= must be an absolute path", NULL);
        if (cfg->accept_connections)
            hs_diag_add(diags, 0, HS_DIAG_ERROR,
                        "Type=forking cannot be used with Accept=yes: the "
                        "instance is the connection, not a daemon behind it",
                        NULL);
    }
    if (cfg->pid_file && cfg->pid_file[0] &&
        cfg->type != HS_SVC_TYPE_FORKING)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "PIDFile= is read only for Type=forking; for every other "
                    "type the process the manager spawned is the unit",
                    "systemd honours it for other types too, by writing the "
                    "manager's own child pid into the file");

    /* KillMode=none without a shutdown command means the only thing that will
     * ever end the service is the SIGKILL at the deadline: a stop that always
     * costs the full TimeoutStopSec=. */
    if (cfg->kill_mode == HS_KILL_NONE && !cfg->exec_stop)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "KillMode=none without ExecStop= leaves the process to run "
                    "until TimeoutStopSec= expires",
                    "the stop will wait out the whole budget, then SIGKILL");

    /* A limit above the manager's own hard limit can only be set by a
     * privileged start; every other start will fail at setrlimit() with the
     * unit looking fine on paper. */
    {
        size_t i;

        for (i = 0; i < hs_rlimit_slot_count; i++) {
            const struct hs_rlimit_slot *slot = &hs_rlimit_slots[i];
            int64_t v =
                *(const int64_t *)((const char *)cfg + slot->offset);
            struct rlimit rl;
            char note[192];

            if (v == HS_LIMIT_UNSET || v == HS_LIMIT_INFINITY)
                continue;
            if (getrlimit(slot->resource, &rl) != 0 ||
                rl.rlim_max == RLIM_INFINITY)
                continue;
            if ((uint64_t)rl.rlim_max >= (uint64_t)v)
                continue;
            (void)snprintf(note, sizeof(note),
                           "%s= asks for %lld; the manager's hard limit is "
                           "%llu", slot->key, (long long)v,
                           (unsigned long long)rl.rlim_max);
            hs_diag_add(diags, 0, HS_DIAG_WARN,
                        "the limit is above what the manager can hand out; "
                        "the start will fail unless it runs with privilege",
                        note);
        }
    }

    /* User= is an identity for a process to run as. A trigger has no process
     * of its own, so the key there is a promise to nobody. */
    if ((cfg->exec_user || cfg->exec_group) &&
        (cfg->kind == HS_UNIT_SOCKET || cfg->kind == HS_UNIT_TIMER))
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "User= and Group= have no effect here: this unit runs no "
                    "process; put them in its .service",
                    NULL);

    /* A stop signal the process cannot answer is a stop that waits out
     * TimeoutStopSec= every time. Both are legal -- an author may mean it --
     * but neither is what a hurried reader thinks it is. */
    if (cfg->kill_signal == SIGKILL)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "KillSignal=SIGKILL gives the process no chance to shut "
                    "down; the escalation is SIGKILL already",
                    "use the default SIGTERM unless the shutdown work is "
                    "not wanted");
    else if (cfg->kill_signal == SIGSTOP)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "KillSignal=SIGSTOP stops the process without ending it: "
                    "every stop will wait for TimeoutStopSec= and then SIGKILL",
                    NULL);

    /* RemainAfterExit= answers "the work is done", and only a one-shot has
     * work that ends. A simple service that exits is over; a notify service
     * is active while its process is. Accepting the key there would promise a
     * state the unit can never hold. */
    if (cfg->exec_reload &&
        (cfg->kind == HS_UNIT_SOCKET || cfg->kind == HS_UNIT_TIMER ||
         cfg->type == HS_SVC_TYPE_INTERNAL))
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "ExecReload will never run: this unit has no process to "
                    "reload",
                    NULL);
    /* The same silence applies to the directory keys: they are handed to a
     * child through its environment and the child is the whole point. A
     * socket unit that wants its socket file in /run keeps saying so with
     * ListenStream=, which is where the path already lives. */
    if ((cfg->runtime_directory.len > 0 || cfg->state_directory.len > 0 ||
         cfg->cache_directory.len > 0 || cfg->logs_directory.len > 0) &&
        (cfg->kind == HS_UNIT_SOCKET || cfg->kind == HS_UNIT_TIMER ||
         cfg->type == HS_SVC_TYPE_INTERNAL))
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "RuntimeDirectory= / StateDirectory= / CacheDirectory= / "
                    "LogsDirectory= have no effect: this unit starts no "
                    "process",
                    NULL);
    /* A watchdog needs a process that stays up to answer, and a channel to
     * answer on: oneshot has no steady state to watch, internal has no
     * process, and a timer/socket unit has neither. */
    if (cfg->watchdog_ms > 0 &&
        (cfg->kind == HS_UNIT_SOCKET || cfg->kind == HS_UNIT_TIMER ||
         cfg->type == HS_SVC_TYPE_INTERNAL ||
         cfg->type == HS_SVC_TYPE_ONESHOT))
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "WatchdogSec= has no effect: this unit has no long-running "
                    "process to watch",
                    NULL);
    /* Both of these are per-process settings, and a unit with no process
     * cannot hold them. */
    if (cfg->umask_mode != HS_UMASK_UNSET &&
        (cfg->kind == HS_UNIT_SOCKET || cfg->kind == HS_UNIT_TIMER ||
         cfg->type == HS_SVC_TYPE_INTERNAL))
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "UMask= has no effect: this unit starts no process",
                    NULL);
    if ((cfg->nice != HS_TUNE_UNSET || cfg->oom_score_adj != HS_TUNE_UNSET) &&
        (cfg->kind == HS_UNIT_SOCKET || cfg->kind == HS_UNIT_TIMER ||
         cfg->type == HS_SVC_TYPE_INTERNAL))
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "Nice= / OOMScoreAdjust= have no effect: this unit starts "
                    "no process",
                    NULL);
    if (cfg->nice != HS_TUNE_UNSET && hs_tune_nice(cfg->nice) != cfg->nice)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "Nice= outside -20..19: it will be clamped",
                    "the kernel has no other values; systemd refuses the unit "
                    "instead");
    /* Not an error even for an unprivileged manager: the refusal happens in
     * the child and fails that one start, which is the honest outcome. */
    if (cfg->nice != HS_TUNE_UNSET && hs_tune_nice(cfg->nice) < 0)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "Nice= below 0 needs CAP_SYS_NICE; without it the start "
                    "fails",
                    NULL);
    if (cfg->oom_score_adj != HS_TUNE_UNSET &&
        hs_tune_oom(cfg->oom_score_adj) != cfg->oom_score_adj)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "OOMScoreAdjust= outside -1000..1000: it will be clamped",
                    NULL);
    if (cfg->oom_score_adj != HS_TUNE_UNSET &&
        hs_tune_oom(cfg->oom_score_adj) < 0)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "OOMScoreAdjust= below 0 needs CAP_SYS_RESOURCE; without "
                    "it the start fails",
                    NULL);
    if (cfg->remain_after_exit && cfg->type != HS_SVC_TYPE_ONESHOT)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "RemainAfterExit= only applies to Type=oneshot", NULL);
    /* A one-shot's success is final: there is no fifth state and no
     * ever_started flag, so "come back" for a unit that already did its job
     * can only mean "do it again". Measured before this rule existed: a
     * oneshot with Restart=always re-ran twelve times in 1.2s, and
     * RestartLimit= defaults to -1, so nothing would have stopped it. A
     * migration or a log rotation is not a job to run in a loop; systemd
     * refuses the same pair, and for the same reason. */
    if (cfg->kind == HS_UNIT_SERVICE && cfg->type == HS_SVC_TYPE_ONESHOT &&
        cfg->restart == HS_RESTART_ALWAYS)
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "Restart=always on Type=oneshot: a successful run is the "
                    "end of this unit, and restarting it repeats the work",
                    "use Restart=on-failure for a job that should be retried");
}
