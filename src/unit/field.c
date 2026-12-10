/*
 * The field table. This file is a data table, and is allowed by DESIGN 18 to
 * exceed the usual density of code: every line here is one documented field.
 *
 * Adding a key means adding one line here and nothing else — the loader, the
 * checker's suggestions and `helmsman-check --fields` are all driven by it.
 */
#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include <stddef.h>
#include <string.h>

static const struct hs_field_choice service_types[] = {
    { "simple", HS_SVC_TYPE_SIMPLE },
    { "oneshot", HS_SVC_TYPE_ONESHOT },
    { "internal", HS_SVC_TYPE_INTERNAL },
    { NULL, 0 },
};

static const struct hs_field_choice restart_policies[] = {
    { "no", HS_RESTART_NO },
    { "on-failure", HS_RESTART_ON_FAILURE },
    { "always", HS_RESTART_ALWAYS },
    { NULL, 0 },
};

static const struct hs_field_choice log_targets[] = {
    { "none", HS_LOG_NONE },
    { "file", HS_LOG_FILE },
    { "console", HS_LOG_CONSOLE },
    { NULL, 0 },
};

#define F(section, name, kind, member, choices, help) \
    { section, name, NULL, kind, offsetof(struct hs_service_config, member), \
      choices, help }
#define FA(section, name, alias, kind, member, choices, help) \
    { section, name, alias, kind, offsetof(struct hs_service_config, member), \
      choices, help }

const struct hs_field hs_service_fields[] = {
    F("Unit", "Description", HS_FIELD_STRING, description, NULL,
      "One line shown by `helmsman status`."),
    F("Unit", "After", HS_FIELD_STRVEC, after, NULL,
      "Ordering only: start after these services. Adds no dependency."),
    F("Unit", "Before", HS_FIELD_STRVEC, before, NULL,
      "Ordering only: start before these services. Adds no dependency."),
    FA("Unit", "Requires", "depends-on", HS_FIELD_STRVEC, requires, NULL,
       "Hard dependency: if it fails to start, this service is not started. "
       "dinit's spelling depends-on is accepted too."),
    FA("Unit", "Wants", "waits-for", HS_FIELD_STRVEC, wants, NULL,
       "Soft dependency: try to start it, ignore its failure. "
       "dinit's spelling waits-for is accepted too."),
    FA("Unit", "Depends-ms", "depends-ms", HS_FIELD_STRVEC, depends_ms, NULL,
       "Milestone dependency: it must reach started once, then it is "
       "forgotten. Its later failure does not affect this service."),

    F("Service", "Type", HS_FIELD_ENUM, type, service_types,
      "simple: long-running process. oneshot: runs to completion. "
      "internal: no process, state only."),
    F("Service", "ExecStart", HS_FIELD_STRING, exec_start, NULL,
      "Absolute path to the program, followed by its arguments."),
    F("Service", "WorkingDirectory", HS_FIELD_STRING, working_directory, NULL,
      "Directory the program starts in. Empty means /."),
    F("Service", "Environment", HS_FIELD_STRVEC, environment, NULL,
      "One KEY=value per line; may repeat. Inherited by the program."),
    F("Service", "Restart", HS_FIELD_ENUM, restart, restart_policies,
      "Restart policy after the process exits."),
    F("Service", "RestartDelay", HS_FIELD_DURATION, restart_delay_ms, NULL,
      "Delay before a restart, e.g. 200ms or 1s. Default 200ms."),
    F("Service", "RestartLimit", HS_FIELD_INT, restart_limit, NULL,
      "Give up after this many consecutive restarts. -1 means never."),
    F("Service", "StopTimeout", HS_FIELD_DURATION, stop_timeout_ms, NULL,
      "How long SIGTERM may be ignored before SIGKILL. Default 10s."),
    F("Service", "StandardOutput", HS_FIELD_ENUM, log_type, log_targets,
      "Where the program's stdout and stderr go."),
    F("Service", "LogFile", HS_FIELD_STRING, log_file, NULL,
      "File to append output to when StandardOutput=file."),
    F("Service", "AutoStart", HS_FIELD_BOOL, auto_start, NULL,
      "Start this service when the manager starts. Default yes."),
    F("Service", "RunAsConsole", HS_FIELD_BOOL, run_as_console, NULL,
      "Attach the service to the console for interactive input."),

    F("Install", "WantedBy", HS_FIELD_STRVEC, wanted_by, NULL,
      "Services that should start this one. Not yet consumed."),
};

const size_t hs_service_field_count =
    sizeof(hs_service_fields) / sizeof(hs_service_fields[0]);

const struct hs_field *hs_field_find(const char *section, const char *name)
{
    size_t i;

    for (i = 0; i < hs_service_field_count; i++) {
        const struct hs_field *f = &hs_service_fields[i];

        if (strcmp(f->section, section) != 0)
            continue;
        if (strcmp(f->name, name) == 0)
            return f;
        if (f->alias && strcmp(f->alias, name) == 0)
            return f;
    }
    return NULL;
}
