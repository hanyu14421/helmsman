#include "helmsman/env.h"

#include <string.h>

bool hs_env_name_ok(const char *name, size_t len)
{
    size_t i;

    if (!name || len == 0 || len >= HS_ENV_NAME_MAX)
        return false;
    /* POSIX: no leading digit, and no '=' -- callers usually split on '='
     * first, but a name checked on its own must reject one too. */
    if (name[0] >= '0' && name[0] <= '9')
        return false;
    for (i = 0; i < len; i++) {
        char c = name[i];

        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return false;
    }
    return true;
}

bool hs_env_assignment_ok(const char *entry, const char **why)
{
    const char *eq;
    size_t value_len;

    if (why)
        *why = NULL;
    if (!entry || entry[0] == '\0') {
        if (why)
            *why = "the assignment is empty";
        return false;
    }
    eq = strchr(entry, '=');
    if (!eq) {
        if (why)
            *why = "there is no '=' in it";
        return false;
    }
    if (eq == entry) {
        if (why)
            *why = "the name before '=' is empty";
        return false;
    }
    if (!hs_env_name_ok(entry, (size_t)(eq - entry))) {
        if (why)
            *why = "a name is letters, digits and '_', and does not start "
                   "with a digit";
        return false;
    }
    value_len = strlen(eq + 1);
    if (value_len >= HS_ENV_VALUE_MAX) {
        if (why)
            *why = "the value is too long";
        return false;
    }
    return true;
}
