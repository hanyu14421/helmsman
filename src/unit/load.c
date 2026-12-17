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
    case HS_FIELD_STDIN: {
        const char *path = NULL;
        enum hs_stdin_target target;

        if (strcmp(value, "null") == 0 || strcmp(value, "none") == 0) {
            target = HS_STDIN_NULL;
        } else if (strcmp(value, "inherit") == 0) {
            target = HS_STDIN_INHERIT;
        } else if (strncmp(value, "file:", 5) == 0) {
            target = HS_STDIN_FILE;
            path = value + 5;
        } else {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR, "unknown value",
                        "expected one of: null, inherit, file:PATH");
            return -EINVAL;
        }
        if (path && (path[0] != '/' || path[1] == '\0')) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "the input path must be absolute",
                        "write file:/etc/foo, not file:foo");
            return -EINVAL;
        }
        free(cfg->stdin_file);
        cfg->stdin_file = NULL;
        if (path) {
            cfg->stdin_file = hs_strdup(path);
            if (!cfg->stdin_file)
                return -ENOMEM;
        }
        cfg->stdin_type = target;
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
    case HS_FIELD_ORDER: /* never reaches apply_scalar: it is a list key */
        return 0;
    }
    return -EINVAL;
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
    if (hs_field_names_units(field) && !hs_value_unit_name_ok(value)) {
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

/* One command line, many keys: the checks and the quoting are identical, and a
 * unit that wrote RunStop= must be able to use every quote Run= can. The key
 * is an argument because the message has to name the line the unit wrote. */
static void check_command(const char *key, const char *line,
                          struct hs_cmdline *cmd, struct hs_diag_list *diags)
{
    char msg[160];
    char why[96];

    if (!line)
        return;
    hs_unit_check_dialect(key, line, diags);
    if (line[0] == '-')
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
                    "Run=/bin/echo \"a b\"");
    }
}

static void check_required(struct hs_service_config *cfg,
                           struct hs_diag_list *diags)
{
    /* A mount unit's required keys are What=/Where=, checked with the rest of
     * its rules; running Run= past this point would only report the
     * consequence ("Ready=none ignores Run") of the real mistake. */
    if (cfg->kind == HS_UNIT_MOUNT)
        return;
    /* A socket unit has no process of its own: its .service runs. */
    bool needs_exec = cfg->kind == HS_UNIT_SERVICE &&
                      cfg->type != HS_SVC_TYPE_INTERNAL;

    if (needs_exec && (!cfg->exec_start || cfg->exec_start[0] == '\0')) {
        hs_diag_add(diags, 0, HS_DIAG_ERROR, "Run= is required", NULL);
    } else if (!needs_exec && cfg->exec_start) {
        hs_diag_add(diags, 0, HS_DIAG_WARN, "Ready=none ignores Run=", NULL);
    }
    if (cfg->exec_stop && !needs_exec)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "Ready=none has no process: RunStop= will never run",
                    NULL);
    if (cfg->exec_start_pre.len > 0 && !needs_exec)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "this unit runs no process of its own: "
                    "RunBefore= will never run",
                    NULL);
    if (cfg->exec_start_post.len > 0 && !needs_exec)
        hs_diag_add(diags, 0, HS_DIAG_WARN,
                    "this unit runs no process of its own: "
                    "RunAfter= will never run",
                    NULL);
    /* Ready=none never runs a command, so its spelling is not checked either:
     * warning about a line we documented as ignored is enough. */
    check_command("Run", needs_exec ? cfg->exec_start : NULL, &cfg->cmd,
                  diags);
    check_command("RunStop", cfg->exec_stop, &cfg->cmd_stop, diags);
    check_command("RunReload", cfg->exec_reload, &cfg->cmd_reload, diags);
    /* The three list keys are split at spawn time, so their lines never reach
     * check_command(); the dialect checks read the text and do not need the
     * split. Running a line that begins with '-' is exactly the case that
     * reached execve() with a literal "-/bin/false" before this. */
    hs_unit_check_lines("RunBefore", &cfg->exec_start_pre, diags);
    hs_unit_check_lines("RunAfter", &cfg->exec_start_post, diags);
    hs_unit_check_lines("RunStopPost", &cfg->exec_stop_post, diags);
    /* Chain-to= is the one scalar that names a unit, and it was checked
     * nowhere: a path in it was accepted at load time and failed at handover,
     * where the line number is gone. */
    if (cfg->chain_to &&
        !hs_value_unit_name_ok(cfg->chain_to))
        hs_diag_add(diags, 0, HS_DIAG_ERROR,
                    "Chain-to= must be a unit name, not a path", NULL);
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

        if (!hs_unit_section_known(e->section)) {
            bool reported = false;

            /* Annotations are ignored on purpose; anything else is a typo
             * whose whole section -- dependencies, ordering, restart policy --
             * would otherwise vanish while the unit still started. A warning
             * is the wrong severity for that: it leaves `helmsman-check`
             * exiting 0 on a unit that does not mean what it says. */
            if (hs_unit_section_extension(e->section))
                continue;
            for (k = 0; k < nunknown; k++) {
                if (strcmp(unknown_sections[k], e->section) == 0)
                    reported = true;
            }
            if (!reported) {
                char buf[160];
                const char *near = hs_unit_suggest_section(e->section);

                if (nunknown < HS_ARRAY_LEN(unknown_sections))
                    unknown_sections[nunknown++] = e->section;
                (void)snprintf(buf, sizeof(buf), "unknown section [%s]",
                               e->section);
                hs_diag_add(diags, e->section_lineno, HS_DIAG_ERROR, buf,
                            near ? near
                                 : "known sections: Unit, Service, Socket, "
                                   "Timer, Mount, Install; [X-...] is ignored");
            }
            continue;
        }
        field = hs_field_find(e->section, e->key);
        if (!field) {
            const char *why = NULL;
            const char *moved = hs_field_rename(e->section, e->key, &why);
            const char *hint = suggest_key(e->section, e->key);
            char buf[192];

            if (moved) {
                /* A key that used to be right and is now a different word.
                 * Saying "unknown" would send the reader looking for a typo
                 * in a spelling that was correct yesterday. */
                (void)snprintf(buf, sizeof(buf), "renamed: write %s", moved);
                hs_diag_add(diags, e->lineno, HS_DIAG_ERROR, buf,
                            "this dialect renamed the key; `helmsman-check "
                            "--migrate` rewrites a unit file");
                continue;
            }
            (void)snprintf(buf, sizeof(buf), "unknown key \"%s\"", e->key);
            hs_diag_add(diags, e->lineno, HS_DIAG_ERROR, buf,
                        hint ? hint : "run `helmsman-check --fields` for the list");
            continue;
        }
        if (field->kind != HS_FIELD_STRVEC &&
            field->kind != HS_FIELD_ORDER &&
            already_seen(seen, nseen, field))
            dup = true;
        if (dup)
            hs_diag_add(diags, e->lineno, HS_DIAG_WARN,
                        "key repeated, the last value wins", field->name);
        else if (field->kind != HS_FIELD_STRVEC &&
                 field->kind != HS_FIELD_ORDER &&
                 nseen < HS_ARRAY_LEN(seen))
            seen[nseen++] = field;

        if (field->kind == HS_FIELD_STRVEC)
            rc = apply_strvec(cfg, field, e->value, e->lineno, diags);
        else if (field->kind == HS_FIELD_ORDER)
            rc = hs_value_order(cfg, e->value, e->lineno, diags);
        else
            rc = apply_scalar(cfg, field, e->value, e->lineno, diags);
        if (rc == -ENOMEM) {
            hs_ini_free(&ini);
            return rc;
        }
        /* The section is the unit's claim about what it is, whatever keys it
         * ended up with; the kind rules read this. */
        if (rc == 0) {
            if (strcmp(e->section, "Socket") == 0)
                cfg->socket_seen = true;
            cfg->sections |= hs_unit_section_bit(e->section);
        }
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
    if (len > strlen(HS_UNIT_SUFFIX_MOUNT) &&
        strcmp(name + len - strlen(HS_UNIT_SUFFIX_MOUNT),
               HS_UNIT_SUFFIX_MOUNT) == 0)
        return HS_UNIT_MOUNT;
    if (len > strlen(HS_UNIT_SUFFIX_SWAP) &&
        strcmp(name + len - strlen(HS_UNIT_SUFFIX_SWAP),
               HS_UNIT_SUFFIX_SWAP) == 0)
        return HS_UNIT_MOUNT;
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
