#include "value.h"

#include "helmsman/unit.h"

#include "helmsman/compat.h"
#include "helmsman/str.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

bool hs_value_bool(const char *value, bool *out)
{
    static const char *const yes[] = { "yes", "true", "on", "1" };
    static const char *const no[] = { "no", "false", "off", "0" };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(yes); i++) {
        if (strcmp(value, yes[i]) == 0) {
            *out = true;
            return true;
        }
        if (strcmp(value, no[i]) == 0) {
            *out = false;
            return true;
        }
    }
    return false;
}

bool hs_value_duration_ms(const char *value, uint64_t *out)
{
    static const struct {
        const char *name;
        uint64_t ms;
    } scales[] = {
        { "ms", 1 },      { "min", 60000 }, { "s", 1000 },
        { "h", 3600000 }, { "d", 86400000 },
    };
    const char *p = value;
    uint64_t total = 0;

    if (*p == '\0')
        return false;
    for (;;) {
        uint64_t num = 0;
        uint64_t mul = 0;
        size_t i;
        bool digits = false;

        while (*p == ' ' || *p == '\t')
            p++;
        while (*p >= '0' && *p <= '9') {
            unsigned digit = (unsigned)(*p - '0');

            digits = true;
            if (num > (UINT64_MAX - digit) / 10)
                return false;
            num = num * 10 + digit;
            p++;
        }
        if (!digits)
            return false;
        for (i = 0; i < HS_ARRAY_LEN(scales); i++) {
            size_t n = strlen(scales[i].name);

            if (strncmp(p, scales[i].name, n) == 0) {
                mul = scales[i].ms;
                p += n;
                break;
            }
        }
        /* No unit means seconds, as in systemd: `RestartSec=5` is five of
         * them, and a stray letter still fails on the next round. */
        if (mul == 0) mul = 1000;
        if (num > UINT64_MAX / mul)
            return false;
        if (total > UINT64_MAX - num * mul)
            return false;
        total += num * mul;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '\0')
            break;
    }
    if (total > (uint64_t)365 * 24 * 3600 * 1000)
        return false;
    *out = total;
    return true;
}

bool hs_value_int(const char *value, long *out)
{
    char *end = NULL;
    long v;

    errno = 0;
    v = strtol(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || v < -1000000L ||
        v > 1000000L)
        return false;
    *out = v;
    return true;
}

bool hs_value_mode(const char *text, unsigned *out)
{
    char *end = NULL;
    unsigned long v;

    if (strcmp(text, "true") == 0 || strcmp(text, "yes") == 0 ||
        strcmp(text, "on") == 0) {
        *out = 0666;
        return true;
    }
    if (strcmp(text, "false") == 0 || strcmp(text, "no") == 0 ||
        strcmp(text, "off") == 0) {
        *out = 0600;
        return true;
    }
    if (text[0] < '0' || text[0] > '7')
        return false;
    v = strtoul(text, &end, 8);
    if (!end || *end != '\0' || v > 07777)
        return false;
    *out = (unsigned)v;
    return true;
}

bool hs_value_limit(const char *value, int64_t *out)
{
    int64_t v = 0;
    const char *p = value;

    if (strcmp(value, "infinity") == 0 || strcmp(value, "max") == 0) {
        *out = HS_LIMIT_INFINITY;
        return true;
    }
    if (*p == '+')
        p++;
    if (!*p)
        return false;
    for (; *p; p++) {
        unsigned digit;

        if (*p < '0' || *p > '9')
            return false;
        digit = (unsigned)(*p - '0');
        if (v > (INT64_MAX - (int64_t)digit) / 10)
            return false;
        v = v * 10 + (int64_t)digit;
    }
    *out = v;
    return true;
}

bool hs_value_unit_name_ok(const char *name)
{
    if (!name || name[0] == '\0' || name[0] == '.' || name[0] == '@')
        return false;
    if (strchr(name, '/') != NULL)
        return false;
    return strlen(name) < HS_GRAPH_NAME_MAX;
}

bool hs_field_names_units(const struct hs_field *field)
{
    static const char *const names[] = {
        "Gate", "Bound", "Follow", "Ask", "Reach", "WantedBy", "Chain-to",
        /* The keys that name a unit without being edges: a conflict, a trigger
         * and a socket's service are all names the loader will later look up,
         * so a '/' in one of them is the same typo as a '/' in Gate=. */
        "Conflicts", "OnFailure", "OnSuccess",
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(names); i++) {
        if (strcmp(field->name, names[i]) == 0)
            return true;
    }
    return false;
}

/*
 * Order= is the one key whose value is a sentence: a direction word, then the
 * names it applies to, and it may switch direction in the same line. Each word
 * appends, so `Order=after a` on one line and `Order=after b` on the next mean
 * what one line saying both means -- unlike the scalar keys, a second Order=
 * line is not a correction.
 *
 * Nothing here gates anything. The lists are preferences read when two units
 * are both ready to move; that is why a ring of them is tolerated at load time
 * (see Order rings in DESIGN) and a ring of Gate= is not.
 */
int hs_value_order(struct hs_service_config *cfg, const char *value,
                   unsigned lineno, struct hs_diag_list *diags)
{
    char copy[1024];
    char *word;
    struct hs_strvec *to = NULL;
    size_t n = strlen(value);

    if (n >= sizeof copy) {
        hs_diag_add(diags, lineno, HS_DIAG_ERROR, "Order= is too long",
                    "one Order= line holds up to 1023 characters; split it");
        return -EINVAL;
    }
    memcpy(copy, value, n + 1);

    for (word = strtok(copy, " ,\t"); word != NULL;
         word = strtok(NULL, " ,\t")) {
        if (strcmp(word, "after") == 0) {
            to = &cfg->after;
            continue;
        }
        if (strcmp(word, "before") == 0) {
            to = &cfg->before;
            continue;
        }
        if (to == NULL) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "Order= names a direction first",
                        "write Order=after <unit> or Order=before <unit>");
            return -EINVAL;
        }
        if (!hs_value_unit_name_ok(word)) {
            hs_diag_add(diags, lineno, HS_DIAG_ERROR,
                        "not a valid unit name",
                        "a name is non-empty, has no '/', and does not start "
                        "with '.' or '@'");
            return -EINVAL;
        }
        if (hs_strvec_push_dup(to, word) != 0)
            return -ENOMEM;
    }
    if (to == NULL) {
        hs_diag_add(diags, lineno, HS_DIAG_ERROR, "Order= names nothing",
                    "write Order=after <unit> or Order=before <unit>");
        return -EINVAL;
    }
    return 0;
}
