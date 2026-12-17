/*
 * helmsman-check: validate unit files without starting anything.
 *
 * Exit 0 when every file loads, 1 when any diagnostic is an error, 2 on a
 * usage or I/O problem. The same loader runs in PID 1, so a unit that passes
 * here is accepted there.
 */
#include "helmsman/cgroup.h"
#include "helmsman/compat.h"
#include "helmsman/file.h"
#include "helmsman/unit.h"
#include "unit/value.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_UNIT_BYTES (1024 * 1024)

/* The name the unit wrote, so the message quotes it back instead of a number. */
static const char *kill_mode_name(enum hs_kill_mode mode)
{
    switch (mode) {
    case HS_KILL_CONTROL_GROUP:
        return "control-group";
    case HS_KILL_MIXED:
        return "mixed";
    case HS_KILL_NONE:
        return "none";
    case HS_KILL_PROCESS:
        break;
    }
    return "process";
}

static void print_fields(void)
{
    size_t i;

    for (i = 0; i < hs_service_field_count; i++) {
        const struct hs_field *f = &hs_service_fields[i];
        const struct hs_field_choice *c;

        printf("[%s] %s = ", f->section, f->name);
        switch (f->kind) {
        case HS_FIELD_STRING:
            printf("<string>");
            break;
        case HS_FIELD_BOOL:
            printf("yes|no");
            break;
        case HS_FIELD_LIMIT:
            printf("<number>|infinity");
            break;
        case HS_FIELD_INT:
            printf("<integer>");
            break;
        case HS_FIELD_DURATION:
            printf("<duration>");
            break;
        case HS_FIELD_STDOUT:
            printf("none|console|file:PATH|append:PATH");
            break;
        case HS_FIELD_STDIN:
            printf("null|inherit|file:PATH");
            break;
        case HS_FIELD_ORDER:
            printf("after <unit>|before <unit>");
            break;
        case HS_FIELD_ENUM:
            for (c = f->choices; c && c->name; c++)
                printf("%s%s", c->name, c[1].name ? "|" : "");
            break;
        case HS_FIELD_STRVEC:
            printf("<string, may repeat>");
            break;
        case HS_FIELD_MODE:
            printf("<octal mode, e.g. 0660>");
            break;
        case HS_FIELD_SIGNAL:
            printf("<signal name, e.g. SIGTERM>");
            break;
        case HS_FIELD_STATUS_SET:
            printf("<exit statuses and signal names, e.g. 3 SIGSEGV>");
            break;
        }
        printf("\n    %s\n", f->help);
        /* The dialect a key's meaning comes from, and the one sentence that
         * differs. Both are printed from the field table itself: the docs
         * restate this text, they do not own it. */
        if (f->diverges || f->origin != HS_FIELD_FROM_SYSTEMD) {
            const char *tag = f->origin == HS_FIELD_OWN
                                  ? "own"
                                  : f->origin == HS_FIELD_FROM_DINIT ? "dinit"
                                                                    : "systemd";

            printf("    [%s] %s\n", tag,
                   f->diverges ? f->diverges
                               : "systemd has no key of this name");
        }
    }
}

static int check_one(const char *path)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    char name[128];
    char *text;
    size_t len = 0;
    size_t i;
    size_t errors;
    int rc;

    text = hs_file_read(path, MAX_UNIT_BYTES, &len);
    if (!text) {
        fprintf(stderr, "%s: cannot read: %s\n", path, strerror(errno));
        return 2;
    }
    hs_service_config_init(&cfg);
    /* The suffix decides what rules apply, exactly as it does at load time in
     * PID 1: checking a .timer as if it were a service reported "Run is
     * required" and never looked at a trigger. */
    rc = hs_unit_load_kind(text, len, &cfg, hs_unit_kind_of_name(path),
                           &diags);
    free(text);
    /* The one rule that needs the file name: a mount unit is named after the
     * path it mounts, and `helmsman-check` is where that can be said before
     * the manager ever tries to load it. */
    if (rc == 0) {
        hs_unit_name_from_path(path, name, sizeof(name));
        hs_unit_check_mount_name(&cfg, name, &diags);
    }
    /* hs_unit_load_kind() already ran the kind rules; running them again
     * printed every warning twice. */

    if (rc == -ENOMEM) {
        fprintf(stderr, "%s: out of memory\n", path);
        hs_service_config_free(&cfg);
        return 2;
    }
    hs_unit_name_from_path(path, name, sizeof(name));
    /* A KillMode= wider than the main process is a claim about the machine,
     * and the file cannot answer it: without a delegated cgroup the stop
     * reaches the process group, which a service that calls setsid() leaves.
     * Said here, where a person is reading the answer, rather than as a line
     * of boot log nobody asked for. A warning, not an error -- the unit runs,
     * it just does not get what it asked for. */
    if (rc == 0 && cfg.kill_mode != HS_KILL_PROCESS && !hs_cgroup_available()) {
        char message[160];

        (void)snprintf(message, sizeof(message),
                       "KillMode=%s cannot reach the whole service here",
                       kill_mode_name(cfg.kill_mode));
        hs_diag_add(&diags, 0, HS_DIAG_WARN, message,
                    "no cgroup on this machine: the stop reaches the process "
                    "group");
    }
    errors = 0;
    for (i = 0; i < diags.count; i++) {
        const struct hs_diag *d = &diags.items[i];

        if (d->severity == HS_DIAG_ERROR)
            errors++;
        /* A diagnostic about the file as a whole has no line to point at,
         * and printing ":0:" would pretend it had. */
        if (d->lineno == 0)
            printf("%s: %s: %s", name,
                   d->severity == HS_DIAG_ERROR ? "error" : "warning",
                   d->message);
        else
            printf("%s:%u: %s: %s", name, d->lineno,
                   d->severity == HS_DIAG_ERROR ? "error" : "warning",
                   d->message);
        if (d->hint[0] != '\0')
            printf(" (%s)", d->hint);
        printf("\n");
    }
    if (rc == 0 && errors == 0)
        printf("%s: ok\n", name);
    hs_service_config_free(&cfg);
    /* The kind rules report through diags, not through the loader's return
     * value: a file the parser read happily can still be the wrong kind of
     * unit, and the exit status has to say so. */
    return (rc == 0 && errors == 0) ? 0 : 1;
}

/* Old key, new spelling, line by line. The section is tracked here because a
 * key is only renamed in the section that owns it: `[Mount] Type=` is a
 * filesystem, not a readiness state. */
/* The line as a NUL-terminated string, newline stripped: the rename helpers
 * take a line, not a window into a file. */
static bool copy_line(const char *line, size_t n, char *raw, size_t cap)
{
    size_t len = n;

    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        len--;
    if (len + 1 > cap)
        return false;
    memcpy(raw, line, len);
    raw[len] = '\0';
    return true;
}

static int migrate_file(const char *path)
{
    char *text = NULL;
    size_t len = 0;
    char section[32] = "";
    char *line;
    char raw[1200];
    char buf[1200];
    int rc = 0;

    text = hs_file_read(path, MAX_UNIT_BYTES, &len);
    if (!text)
        return 2;
    for (line = text; line && *line; ) {
        char *nl = strchr(line, '\n');
        size_t n = nl ? (size_t)(nl - line) + 1 : strlen(line);

        if (n >= sizeof(buf)) {
            fwrite(line, 1, n, stdout);
        } else if (line[0] == '[') {
            /* A header, not a key: remember it and print it as it was. */
            size_t h = strcspn(line, "]\r\n");

            if (h < sizeof(section)) {
                memcpy(section, line + 1, h - 1);
                section[h - 1] = '\0';
            }
            fwrite(line, 1, n, stdout);
        } else if (copy_line(line, n, raw, sizeof(raw)) &&
                   hs_unit_migrate_line(section, raw, buf, sizeof(buf))) {
            /* The new spelling may be shorter; the line's own newline is kept,
             * so a migrated file diffs cleanly against the original. */
            fwrite(buf, 1, strlen(buf), stdout);
            if (n > 0 && line[n - 1] == '\n')
                fputc('\n', stdout);
        } else {
            fwrite(line, 1, n, stdout);
        }
        line = nl ? nl + 1 : NULL;
    }
    free(text);
    return rc;
}

int main(int argc, char **argv)
{
    int status = 0;
    int i;

    if (argc < 2 || strcmp(argv[1], "--help") == 0 ||
        strcmp(argv[1], "-h") == 0) {
        fprintf(stderr,
                "usage: helmsman-check [--fields] FILE...\n"
                "  --fields  list every key the loader understands\n");
        return argc < 2 ? 2 : 0;
    }
    if (strcmp(argv[1], "--fields") == 0) {
        print_fields();
        return 0;
    }
    if (strcmp(argv[1], "--migrate") == 0) {
        if (argc < 3) {
            fprintf(stderr, "usage: helmsman-check --migrate FILE\n");
            return 2;
        }
        return migrate_file(argv[2]);
    }
    for (i = 1; i < argc; i++) {
        int rc = check_one(argv[i]);

        if (rc > status)
            status = rc;
    }
    return status;
}
