/*
 * Unit loader: INI entries -> typed config, plus the diagnostics that make a
 * bad unit file explain itself. Unknown keys are errors, not warnings: a key
 * we do not understand means the author expected behaviour we will not
 * deliver, and starting the service anyway is the dangerous choice.
 */
#include "helmsman/compat.h"
#include "helmsman/calendar.h"
#include "helmsman/install.h"
#include "helmsman/env.h"
#include "helmsman/graph.h"
#include "helmsman/str.h"
#include "helmsman/unit.h"

#include "value.h"

#include <errno.h>
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

void hs_diag_init(struct hs_diag_list *diags)
{
    memset(diags, 0, sizeof(*diags));
}

void hs_diag_add(struct hs_diag_list *diags, unsigned lineno,
                 enum hs_diag_severity severity, const char *message,
                 const char *hint)
{
    struct hs_diag *diag;

    /*
     * Count first, store second. The cap bounds memory, and it must not be
     * able to change the verdict: a file with 40 errors and 32 stored
     * diagnostics is still rejected, not "loaded with warnings".
     */
    if (severity == HS_DIAG_ERROR)
        diags->errors++;
    else
        diags->warnings++;
    if (diags->count >= HS_DIAG_MAX)
        return;
    diag = &diags->items[diags->count++];
    diag->lineno = lineno;
    diag->severity = severity;
    (void)snprintf(diag->message, sizeof(diag->message), "%s", message);
    diag->hint[0] = '\0';
    if (hint)
        (void)snprintf(diag->hint, sizeof(diag->hint), "%s", hint);
}


/*
 * "200ms", "1s", "1min 30s", "2h". Only whole numbers and no bare "m"
 * (minutes are "min"), so that "5m" is rejected instead of being guessed at.
 */


static int edit_distance(const char *a, const char *b, int limit)
{
    int prev[64];
    int cur[64];
    int la = (int)strlen(a);
    int lb = (int)strlen(b);
    int i;
    int j;

    if (la >= 64 || lb >= 64)
        return limit + 1;
    for (j = 0; j <= lb; j++)
        prev[j] = j;
    for (i = 1; i <= la; i++) {
        int best = i;

        cur[0] = i;
        for (j = 1; j <= lb; j++) {
            int sub = prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1);
            int del = prev[j] + 1;
            int ins = cur[j - 1] + 1;
            int m = sub < del ? sub : del;

            m = m < ins ? m : ins;
            cur[j] = m;
            if (m < best)
                best = m;
        }
        if (best > limit)
            return limit + 1;
        memcpy(prev, cur, (size_t)(lb + 1) * sizeof(int));
    }
    return prev[lb];
}

static const char *suggest_key(const char *section, const char *name)
{
    const struct hs_field *best = NULL;
    int best_distance = 3;
    size_t i;

    for (i = 0; i < hs_service_field_count; i++) {
        const struct hs_field *f = &hs_service_fields[i];
        int d;

        if (strcmp(f->section, section) != 0)
            continue;
        d = edit_distance(f->name, name, best_distance);
        if (d < best_distance) {
            best_distance = d;
            best = f;
        }
    }
    return best ? best->name : NULL;
}

/* Octal, except for the two words the boolean spelling used: a unit file
 * written before SocketMode= meant a mode keeps working, and one written
 * against systemd's documentation is right from the start. */

static int apply_scalar(struct hs_service_config *cfg,
                        const struct hs_field *field, const char *value,
                        unsigned lineno, struct hs_diag_list *diags)
{
    char *base = (char *)cfg;

    switch (field->kind) {
    case HS_FIELD_STRING: {
        char **slot = (char **)(void *)(base + field->offset);

        /* "Key=" with nothing after it means "unset", the same as it means
         * for a list. Storing "" instead would make an empty value
         * indistinguishable from an absent one at every use site. */
        if (value[0] == '\0') {
            free(*slot);
            *slot = NULL;
            return 0;
        }
        {
            char *copy = hs_strdup(value);

            if (!copy)
                return -ENOMEM;
            free(*slot);
            *slot = copy;
        }
        return 0;
    }
    case HS_FIELD_BOOL: {
        bool v;

        if (!hs_value_bool(value, &v)) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "expected a boolean (yes/no, true/false, on/off, 1/0)",
                        NULL);
            return -EINVAL;
        }
        *(bool *)(void *)(base + field->offset) = v;
        return 0;
    }
    case HS_FIELD_SIGNAL: {
        int sig = hs_signal_by_name(value);

        if (sig <= 0) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "expected a signal name such as SIGTERM or SIGQUIT",
                        NULL);
            return -EINVAL;
        }
        *(int *)(void *)(base + field->offset) = sig;
        return 0;
    }
    case HS_FIELD_STATUS_SET: {
        struct hs_status_set *set =
            (struct hs_status_set *)(void *)(base + field->offset);
        char err[96];

        err[0] = '\0';
        if (hs_status_set_parse(set, value, err, sizeof(err)) != 0) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        err[0] ? err : "expected a status set", NULL);
            return -EINVAL;
        }
        return 0;
    }
    case HS_FIELD_LIMIT: {
        int64_t v;

        if (!hs_value_limit(value, &v)) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "expected a number or infinity", NULL);
            return -EINVAL;
        }
        *(int64_t *)(void *)(base + field->offset) = v;
        return 0;
    }
    case HS_FIELD_MODE: {
        unsigned v;

        if (!hs_value_mode(value, &v)) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "expected an octal mode such as 0660", NULL);
            return -EINVAL;
        }
        *(unsigned *)(void *)(base + field->offset) = v;
        return 0;
    }
    case HS_FIELD_INT: {
        long v;

        if (!hs_value_int(value, &v)) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "expected an integer between -1000000 and 1000000",
                        NULL);
            return -EINVAL;
        }
        *(long *)(void *)(base + field->offset) = v;
        return 0;
    }
    case HS_FIELD_DURATION: {
        uint64_t v;

        if (!hs_value_duration_ms(value, &v)) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "expected a duration such as 200ms, 1s or 1min 30s",
                        "minutes are \"min\"; there is no bare \"m\"");
            return -EINVAL;
        }
        *(uint64_t *)(void *)(base + field->offset) = v;
        return 0;
    }
    case HS_FIELD_STDOUT: {
        const char *path = NULL;
        enum hs_log_target target;

        if (strcmp(value, "none") == 0 || strcmp(value, "null") == 0) {
            target = HS_LOG_NONE;
        } else if (strcmp(value, "console") == 0) {
            target = HS_LOG_CONSOLE;
        } else if (strncmp(value, "file:", 5) == 0) {
            target = HS_LOG_FILE_TRUNC;
            path = value + 5;
        } else if (strncmp(value, "append:", 7) == 0) {
            target = HS_LOG_FILE;
            path = value + 7;
        } else if (strcmp(value, "pipe") == 0) {
            /* Captured by the manager, read back with `catlog`. */
            target = HS_LOG_PIPE;
        } else {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "unknown value",
                        "expected one of: none, console, pipe, file:PATH, "
                        "append:PATH");
            return -EINVAL;
        }
        if (path && (path[0] != '/' || path[1] == '\0')) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "the log path must be absolute",
                        "write file:/var/log/foo.log, not file:foo.log");
            return -EINVAL;
        }
        free(cfg->log_file);
        cfg->log_file = NULL;
        if (path) {
            cfg->log_file = hs_strdup(path);
            if (!cfg->log_file)
                return -ENOMEM;
        }
        cfg->log_type = target;
        return 0;
    }
    case HS_FIELD_ENUM: {
        const struct hs_field_choice *c;

        for (c = field->choices; c && c->name; c++) {
            if (strcmp(c->name, value) == 0) {
                *(int *)(void *)(base + field->offset) = c->value;
                return 0;
            }
        }
        {
            char hint[160];
            size_t used = 0;

            (void)snprintf(hint, sizeof(hint), "expected one of:");
            used = strlen(hint);
            for (c = field->choices; c && c->name; c++) {
                int got = snprintf(hint + used, sizeof(hint) - used, "%s %s",
                                   c == field->choices ? "" : ",", c->name);

                if (got < 0 || (size_t)got >= sizeof(hint) - used)
                    break;
                used += (size_t)got;
            }
            hs_diag_add(diags, lineno, HS_DIAG_ERROR, "unknown value", hint);
        }
        return -EINVAL;
    }
    case HS_FIELD_STRVEC:
        return 0;
    }
    return -EINVAL;
}

/* Keys whose values are unit names. A name that cannot be a node in the graph
 * is refused here rather than at link time, so `helmsman-check` reports it
 * with a line number while the file is still in the author's hands. */
static bool is_name_field(const struct hs_field *field)
{
    static const char *const names[] = {
        "Requires", "BindsTo", "PartOf", "Wants", "Depends-ms", "After",
        "Before", "WantedBy",
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(names); i++) {
        if (strcmp(field->name, names[i]) == 0)
            return true;
    }
    return false;
}

static bool valid_unit_name(const char *name)
{
    if (name[0] == '\0' || name[0] == '.' || name[0] == '@')
        return false;
    if (strchr(name, '/') != NULL)
        return false;
    return strlen(name) < HS_GRAPH_NAME_MAX;
}

static bool is_dir_field(const struct hs_field *field)
{
    return strcmp(field->name, "RuntimeDirectory") == 0 ||
           strcmp(field->name, "StateDirectory") == 0 ||
           strcmp(field->name, "CacheDirectory") == 0 ||
           strcmp(field->name, "LogsDirectory") == 0;
}

static int check_dir_entries(const struct hs_field *field, const char *value,
                             unsigned lineno, struct hs_diag_list *diags)
{
    char *copy = hs_strdup(value);
    char *word, *save = NULL;
    int rc = 0;

    if (!copy)
        return -ENOMEM;
    for (word = strtok_r(copy, " \t", &save); word;
         word = strtok_r(NULL, " \t", &save)) {
        /* The same rule the runtime applies, so the error carries a line
         * number instead of surfacing as a failed start. */
        if (hs_relpath_ok(word))
            continue;
        hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                    "not a usable directory name", field->name);
        rc = -EINVAL;
        break;
    }
    free(copy);
    return rc;
}

static int apply_strvec(struct hs_service_config *cfg,
                        const struct hs_field *field, const char *value,
                        unsigned lineno, struct hs_diag_list *diags)
{
    struct hs_strvec *vec =
        (struct hs_strvec *)(void *)((char *)cfg + field->offset);

    if (value[0] == '\0') {
        hs_strvec_clear(vec);
        return 0;
    }
    if (is_name_field(field) && !valid_unit_name(value)) {
        hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                    "not a valid unit name",
                    "a name is non-empty, has no '/', and does not start with '.' or '@'");
        return -EINVAL;
    }
    if (is_dir_field(field) && check_dir_entries(field, value, lineno, diags) != 0)
        return -EINVAL;
    if (strcmp(field->name, "Environment") == 0) {
        const char *why = NULL;

        /* The same check a control client's setenv gets. Two doors into one
         * environment must refuse the same things. */
        if (!hs_env_assignment_ok(value, &why)) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR, why,
                        "write it as KEY=value");
            return -EINVAL;
        }
        if (vec->len >= HS_ENV_MAX) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "more Environment= entries than the limit",
                        "the limit is 64; put the rest in EnvironmentFile= "
                        "when that lands");
            return -EINVAL;
        }
    }
    return hs_strvec_push_dup(vec, value);
}

/*
 * The one list of sections. Both the accepted-name check and the typo
 * suggestion walk it, so a section added here cannot be missing from the
 * suggestions -- the two lists drifting apart is a defect this file has
 * already had once.
 */
static const char *const known_sections[] = { "Unit",  "Service", "Socket",
                                              "Timer", "Install" };

/*
 * "[service]" is not a section, and the consequence (every key under it is
 * ignored, then "ExecStart is required" fires somewhere else) is far from the
 * cause. Match case-insensitively and say which section was meant.
 */
static const char *suggest_section(const char *section)
{
    size_t i;
    size_t j;

    for (i = 0; i < HS_ARRAY_LEN(known_sections); i++) {
        if (strlen(known_sections[i]) != strlen(section))
            continue;
        for (j = 0; section[j]; j++) {
            char a = section[j];
            char b = known_sections[i][j];

            if (a >= 'a' && a <= 'z')
                a = (char)(a - 'a' + 'A');
            if (b >= 'a' && b <= 'z')
                b = (char)(b - 'a' + 'A');
            if (a != b)
                break;
        }
        if (!section[j]) {
            static char hint[64];

            (void)snprintf(hint, sizeof(hint),
                           "did you mean [%s]? keys there would be ignored",
                           known_sections[i]);
            return hint;
        }
    }
    return NULL;
}

static bool is_known_section(const char *section)
{
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(known_sections); i++)
        if (strcmp(section, known_sections[i]) == 0)
            return true;
    return false;
}

/*
 * [X-...] is the declared place for annotations this manager does not read: a
 * unit carrying its own metadata must not fail to load because of it. The
 * prefix is the whole point -- it makes "I do not know this" and "you spelt it
 * wrong" different answers instead of one.
 */
static bool is_extension_section(const char *section)
{
    return section[0] == 'X' && section[1] == '-';
}

static bool already_seen(const struct hs_field *const *seen, size_t n,
                         const struct hs_field *field)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (seen[i] == field)
            return true;
    }
    return false;
}

/* One command line, two keys: the checks and the quoting are identical, and a
 * unit that wrote ExecStop= must be able to use every quote ExecStart= can. */
static void check_command(const char *key, const char *line,
                          struct hs_cmdline *cmd, struct hs_diag_list *diags)
{
    char msg[160];
    char why[96];

    if (!line)
        return;
    if (line[0] != '/') {
        (void)snprintf(msg, sizeof(msg), "%s must be an absolute path", key);
        hs_diag_add(diags, 0, HS_DIAG_ERROR, msg,
                    "there is no shell and no PATH search");
    }
    if (hs_cmdline_split(line, cmd, why, sizeof(why)) != 0) {
        (void)snprintf(msg, sizeof(msg), "%s: %s", key, why);
        hs_diag_add(diags, 0, HS_DIAG_ERROR, msg,
                    "quote an argument to keep its spaces: "
                    "ExecStart=/bin/echo \"a b\"");
    }
}

static void check_required(struct hs_service_config *cfg,
                           struct hs_diag_list *diags)
{
    /* A socket unit has no process of its own: its .service runs. */
    bool needs_exec = cfg->kind == HS_UNIT_SERVICE &&
                      cfg->type != HS_SVC_TYPE_INTERNAL;

    if (needs_exec && (!cfg->exec_start || cfg->exec_start[0] == '\0')) {
        hs_diag_add(diags, 0, HS_DIAG_ERROR, "ExecStart is required", NULL);
    } else if (!needs_exec && cfg->exec_start) {
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "Type=internal ignores ExecStart", NULL);
    }
    if (cfg->exec_stop && !needs_exec)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "Type=internal has no process: ExecStop will never run",
                    NULL);
    if (cfg->exec_start_pre.len > 0 && !needs_exec)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "this unit runs no process of its own: "
                    "ExecStartPre will never run",
                    NULL);
    if (cfg->exec_start_post.len > 0 && !needs_exec)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "this unit runs no process of its own: "
                    "ExecStartPost will never run",
                    NULL);
    /* Type=internal never runs ExecStart, so its spelling is not checked
     * either: warning about a line we documented as ignored is enough. */
    check_command("ExecStart", needs_exec ? cfg->exec_start : NULL, &cfg->cmd,
                  diags);
    check_command("ExecStop", cfg->exec_stop, &cfg->cmd_stop, diags);
    check_command("ExecReload", cfg->exec_reload, &cfg->cmd_reload, diags);
    if ((cfg->log_type == HS_LOG_FILE || cfg->log_type == HS_LOG_FILE_TRUNC) &&
        !cfg->log_file) {
        /* Cannot happen through the loader (the path is parsed with the
         * value); kept as an invariant check for configs built in code. */
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "StandardOutput names no log path", NULL);
    }
}

/*
 * The kind comes from the file name, so the loader cannot check it -- the
 * caller sets cfg->kind first and calls this. A socket unit runs nothing and a
 * service unit listens on nothing; either gets an error rather than a unit
 * that silently does half of what the file says.
 */

int hs_unit_load_kind(const char *text, size_t len,
                      struct hs_service_config *cfg, enum hs_unit_kind kind,
                      struct hs_diag_list *diags)
{
    int rc;

    if (!cfg)
        return -EINVAL;
    cfg->kind = kind;
    rc = hs_unit_load(text, len, cfg, diags);
    if (rc == 0)
        hs_unit_check_kind(cfg, diags);
    return rc;
}

int hs_unit_load(const char *text, size_t len, struct hs_service_config *cfg,
                 struct hs_diag_list *diags)
{
    const struct hs_field *seen[48];
    const char *unknown_sections[4];
    size_t nseen = 0;
    size_t nunknown = 0;
    struct hs_ini ini;
    struct hs_ini_error err;
    size_t i;
    int rc;

    hs_diag_init(diags);
    rc = hs_ini_parse(text, len, &ini, &err);
    if (rc == -ENOMEM)
        return rc;
    if (rc != 0) {
        char buf[240];

        (void)snprintf(buf, sizeof(buf), "syntax error: %s", err.message);
        hs_diag_add(diags, err.lineno, HS_DIAG_ERROR, buf, NULL);
        return -EINVAL;
    }

    for (i = 0; i < ini.count; i++) {
        const struct hs_ini_entry *e = &ini.entries[i];
        const struct hs_field *field;
        size_t k;
        bool dup = false;

        if (!is_known_section(e->section)) {
            bool reported = false;

            /* Annotations are ignored on purpose; anything else is a typo
             * whose whole section -- dependencies, ordering, restart policy --
             * would otherwise vanish while the unit still started. A warning
             * is the wrong severity for that: it leaves `helmsman-check`
             * exiting 0 on a unit that does not mean what it says. */
            if (is_extension_section(e->section))
                continue;
            for (k = 0; k < nunknown; k++) {
                if (strcmp(unknown_sections[k], e->section) == 0)
                    reported = true;
            }
            if (!reported) {
                char buf[160];
                const char *near = suggest_section(e->section);

                if (nunknown < HS_ARRAY_LEN(unknown_sections))
                    unknown_sections[nunknown++] = e->section;
                (void)snprintf(buf, sizeof(buf), "unknown section [%s]",
                               e->section);
                hs_diag_add(diags, e->section_lineno, HS_DIAG_ERROR, buf,
                            near ? near
                                 : "known sections: Unit, Service, Socket, "
                                   "Timer, Install; [X-...] is ignored");
            }
            continue;
        }
        field = hs_field_find(e->section, e->key);
        if (!field) {
            const char *hint = suggest_key(e->section, e->key);
            char buf[192];

            (void)snprintf(buf, sizeof(buf), "unknown key \"%s\"", e->key);
            hs_diag_add(diags, e->lineno, HS_DIAG_ERROR, buf,
                        hint ? hint : "run `helmsman-check --fields` for the list");
            continue;
        }
        if (field->kind != HS_FIELD_STRVEC &&
            already_seen(seen, nseen, field))
            dup = true;
        if (dup)
            hs_diag_add(diags, e->lineno, HS_DIAG_WARN,
                        "key repeated, the last value wins", field->name);
        else if (field->kind != HS_FIELD_STRVEC &&
                 nseen < HS_ARRAY_LEN(seen))
            seen[nseen++] = field;

        if (field->kind == HS_FIELD_STRVEC)
            rc = apply_strvec(cfg, field, e->value, e->lineno, diags);
        else
            rc = apply_scalar(cfg, field, e->value, e->lineno, diags);
        if (rc == -ENOMEM) {
            hs_ini_free(&ini);
            return rc;
        }
        /* The section is the unit's claim about what it is, whatever keys it
         * ended up with; the kind rules read this. */
        if (rc == 0 && strcmp(e->section, "Socket") == 0)
            cfg->socket_seen = true;
    }

    hs_ini_free(&ini);
    check_required(cfg, diags);
    return diags->errors ? -EINVAL : 0;
}

enum hs_unit_kind hs_unit_kind_of_name(const char *name)
{
    size_t len;

    if (!name)
        return HS_UNIT_SERVICE;
    len = strlen(name);
    if (len > strlen(HS_UNIT_SUFFIX_SOCKET) &&
        strcmp(name + len - strlen(HS_UNIT_SUFFIX_SOCKET),
               HS_UNIT_SUFFIX_SOCKET) == 0)
        return HS_UNIT_SOCKET;
    if (len > strlen(HS_UNIT_SUFFIX_TIMER) &&
        strcmp(name + len - strlen(HS_UNIT_SUFFIX_TIMER),
               HS_UNIT_SUFFIX_TIMER) == 0)
        return HS_UNIT_TIMER;
    return HS_UNIT_SERVICE;
}

void hs_unit_name_from_path(const char *path, char *buf, size_t cap)
{
    const char *base = path;
    const char *slash;
    size_t len;

    slash = strrchr(path, '/');
    if (slash)
        base = slash + 1;
    /* The suffix stays: "sshd.service" is the unit's name, not "sshd". */
    len = strlen(base);
    if (len >= cap)
        len = cap - 1;
    memcpy(buf, base, len);
    buf[len] = '\0';
}
