/*
 * The bridge from the old spelling to the new one.
 *
 * A rename that only produces an error is a rename that costs every reader an
 * afternoon. The loader refuses the old words (there are no aliases), and this
 * file is the other half: given a line and the section it is in, it writes the
 * line as the current dialect says it. `helmsman-check --migrate` is a thin
 * loop over this function.
 *
 * Two things it deliberately does not do: it does not touch a key it does not
 * know (an unknown key stays unknown, and the checker will still say so), and
 * it does not touch [Mount] Type=, which is a filesystem name and has been
 * called that for forty years.
 */
#include "value.h"

#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include <stdio.h>
#include <string.h>

static const struct hs_migrate_row {
    const char *section;
    const char *from;
    const char *to;
} rows[] = {
    { "Unit", "After", "Order=after" },
    { "Unit", "Before", "Order=before" },
    { "Unit", "Requires", "Gate=" },
    { "Unit", "BindsTo", "Bound=" },
    { "Unit", "PartOf", "Follow=" },
    { "Unit", "Wants", "Ask=" },
    { "Unit", "Depends-ms", "Reach=" },
    { "Unit", "RequiresMountsFor", "GatePath=" },
    { "Service", "Type", "Ready=" },
    { "Service", "RemainAfterExit", "Stay=" },
    { "Service", "AutoStart", "AtBoot=" },
    { "Service", "ExecStartPre", "RunBefore=" },
    { "Service", "ExecStartPost", "RunAfter=" },
    { "Service", "ExecStopPost", "RunStopPost=" },
    { "Service", "ExecStart", "Run=" },
    { "Service", "ExecStop", "RunStop=" },
    { "Service", "ExecReload", "RunReload=" },
};

/* Type= was six answers to "what does started mean"; the answers keep their
 * meaning, so a migration that changed them would be a migration that broke
 * every oneshot in the tree. Anything not in this table (dbus, a typo) is left
 * alone: the loader will name it. */
static const struct hs_type_row {
    const char *from;
    const char *to;
} type_values[] = {
    { "simple", "spawn" },
    { "exec", "exec" },
    { "notify", "notify" },
    { "oneshot", "exit" },
    { "forking", "pid" },
    { "internal", "none" },
};

/* The value of a `Type=` line, rewritten; `value` when it is not ours. */
static const char *ready_for(const char *value)
{
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(type_values); i++) {
        if (strcmp(type_values[i].from, value) == 0)
            return type_values[i].to;
    }
    return value;
}

/* The rewrite, or NULL when the line already says what this dialect says. */
static const char *migrate_prefix(const char *section, const char *key,
                                  size_t keylen, char *out, size_t cap)
{
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(rows); i++) {
        if (strcmp(rows[i].section, section) != 0)
            continue;
        if (strlen(rows[i].from) != keylen ||
            strncmp(rows[i].from, key, keylen) != 0)
            continue;
        (void)snprintf(out, cap, "%s", rows[i].to);
        return out;
    }
    return NULL;
}

bool hs_unit_migrate_line(const char *section, const char *line, char *buf,
                          size_t cap)
{
    const char *eq;
    char prefix[24];
    const char *to;
    size_t keylen;
    int n;

    if (!line || !section || !buf || cap == 0)
        return false;
    eq = strchr(line, '=');
    if (!eq || eq == line)
        return false;
    keylen = (size_t)(eq - line);
    /* A key is letters, digits and '-'; anything else on the left of '=' is
     * the INI parser's business, not ours. */
    for (size_t i = 0; i < keylen; i++) {
        char c = line[i];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    to = migrate_prefix(section, line, keylen, prefix, sizeof(prefix));
    if (!to)
        return false;
    if (strcmp(to, "Ready=") == 0) {
        /* The value side needs the table above; the line keeps its own
         * spacing after the '=' so a hand-written file reads back the same. */
        char value[64];
        const char *rest = eq + 1;
        size_t vlen = strcspn(rest, " \t\r\n");

        if (vlen >= sizeof(value))
            return false;
        memcpy(value, rest, vlen);
        value[vlen] = '\0';
        n = snprintf(buf, cap, "Ready=%s", ready_for(value));
    } else if (to[strlen(to) - 1] == '=') {
        n = snprintf(buf, cap, "%s%s", to, eq + 1);
    } else {
        /* Order=after / Order=before: the old key was the direction. */
        n = snprintf(buf, cap, "%s %s", to, eq + 1);
    }
    return n > 0 && (size_t)n < cap;
}
