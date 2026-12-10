/*
 * The manager environment: NAME=VALUE pairs a control client can change, and
 * that every child started afterwards inherits.
 *
 * This is the outermost layer of DESIGN 9.4. It sits above whatever the
 * manager itself was started with (children inherit that through fork) and
 * below a unit's own Environment=, which a unit file's author controls and a
 * client must not be able to override.
 *
 * Only whole assignments are stored. Replacing a name means finding the entry
 * with that name and swapping the string, so the vector never holds two
 * values for one variable and the last writer wins, the way setenv(3) does.
 */
#include "helmsman/compat.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

static bool env_name_ok(const char *name, size_t len)
{
    size_t i;

    if (!name || len == 0 || len >= HS_ENV_NAME_MAX)
        return false;
    /* POSIX: no leading digit, and no '=' -- the caller splits on '=' already,
     * but a name checked on its own must reject one too. */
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

/* Index of the entry assigning `name`, or (size_t)-1. */
static size_t find_entry(const struct hs_strvec *env, const char *name,
                         size_t name_len)
{
    size_t i;

    for (i = 0; i < env->len; i++) {
        const char *entry = env->items[i];

        if (strncmp(entry, name, name_len) == 0 && entry[name_len] == '=')
            return i;
    }
    return (size_t)-1;
}

int hs_supervisor_setenv(struct hs_supervisor *sup, const char *assign)
{
    const char *eq;
    size_t name_len;
    size_t value_len;
    size_t at;
    char *copy;

    if (!sup || !assign)
        return -EINVAL;
    eq = strchr(assign, '=');
    if (!eq)
        return -EINVAL;
    name_len = (size_t)(eq - assign);
    if (!env_name_ok(assign, name_len))
        return -EINVAL;
    value_len = strlen(eq + 1);
    if (value_len >= HS_ENV_VALUE_MAX)
        return -ENOSPC;

    at = find_entry(&sup->env, assign, name_len);
    if (at == (size_t)-1 && sup->env.len >= HS_ENV_MAX)
        return -ENOSPC;
    copy = hs_strdup(assign);
    if (!copy)
        return -ENOMEM;
    if (at != (size_t)-1) {
        free(sup->env.items[at]);
        sup->env.items[at] = copy;
        return 0;
    }
    if (hs_strvec_push(&sup->env, copy) != 0) {
        free(copy);
        return -ENOMEM;
    }
    return 0;
}

int hs_supervisor_unsetenv(struct hs_supervisor *sup, const char *name)
{
    size_t at;

    if (!sup || !name)
        return -EINVAL;
    if (!env_name_ok(name, strlen(name)))
        return -EINVAL;
    at = find_entry(&sup->env, name, strlen(name));
    if (at == (size_t)-1)
        return -ENOENT;
    free(sup->env.items[at]);
    /* Keep the vector dense: the order is not part of any contract, but a
     * hole would break hs_supervisor_env_at(). */
    for (; at + 1 < sup->env.len; at++)
        sup->env.items[at] = sup->env.items[at + 1];
    sup->env.len--;
    return 0;
}

size_t hs_supervisor_env_count(const struct hs_supervisor *sup)
{
    return sup ? sup->env.len : 0;
}

const char *hs_supervisor_env_at(const struct hs_supervisor *sup, size_t index)
{
    if (!sup || index >= sup->env.len)
        return NULL;
    return sup->env.items[index];
}

int hs_supervisor_signal(struct hs_supervisor *sup, struct hs_service *svc,
                         int sig)
{
    if (!sup || !svc || sig <= 0)
        return -EINVAL;
    if (svc->pid <= 0)
        return -ESRCH;
    if (kill(svc->pid, sig) != 0)
        return -errno;
    return 0;
}
