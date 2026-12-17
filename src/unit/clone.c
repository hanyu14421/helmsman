/*
 * A copy of a unit's configuration, deep enough to outlive the original.
 *
 * Templates are the reason this exists. `foo@.service` is loaded once and then
 * handed to every connection as a separate instance; an instance that shared
 * the template's strings would take them down with it the first time it was
 * replaced, reloaded or freed, and every later instance would read freed
 * memory. The clone is also what makes "the template is a file, an instance is
 * a generation" true in practice: no two of them own the same byte.
 */
#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static int clone_str(char **dst, const char *src)
{
    if (!src) {
        *dst = NULL;
        return 0;
    }
    *dst = strdup(src);
    return *dst ? 0 : -ENOMEM;
}

static int clone_vec(struct hs_strvec *dst, const struct hs_strvec *src)
{
    size_t i;

    if (src->len == 0)
        return 0;
    dst->items = calloc(src->len, sizeof(*dst->items));
    if (!dst->items)
        return -ENOMEM;
    /* len is set before the loop: a failure halfway through leaves the
     * unfilled slots NULL (calloc), and _free() walks exactly this many. */
    dst->len = src->len;
    for (i = 0; i < src->len; i++) {
        dst->items[i] = strdup(src->items[i]);
        if (!dst->items[i])
            return -ENOMEM;
    }
    return 0;
}

/*
 * `buf` holds every argument back to back, each terminated by its own NUL;
 * argv points into it. Copying the bytes and walking them again rebuilds the
 * same shape without another parse -- the split already happened at load time
 * and its quoting rules must not run twice.
 */
static int clone_cmd(struct hs_cmdline *dst, const struct hs_cmdline *src)
{
    char *p;
    size_t i;
    size_t total;

    if (!src->buf || src->argc == 0)
        return 0;
    /* strdup() stops at the first NUL and every argument after argv[0] would
     * be gone -- argv[1] would point at an empty string. The buffer holds all
     * of them back to back, so its length is "up to the last argument". */
    total = (size_t)(src->argv[src->argc - 1] - src->buf) +
            strlen(src->argv[src->argc - 1]) + 1;
    dst->buf = malloc(total);
    if (!dst->buf)
        return -ENOMEM;
    (void)memcpy(dst->buf, src->buf, total);
    p = dst->buf;
    for (i = 0; i < src->argc && i < HS_EXEC_MAX_ARGS; i++) {
        dst->argv[i] = p;
        p += strlen(p) + 1;
    }
    dst->argv[i] = NULL;
    dst->argc = i;
    return 0;
}

int hs_service_config_clone(struct hs_service_config *dst,
                            const struct hs_service_config *src)
{
    int rc;

    if (!dst || !src)
        return -EINVAL;
    /* Scalars (kinds, numbers, flags, timeouts) are values: the copy carries
     * them. Every pointer is dropped first, so a failure below frees only what
     * this call allocated and never the original's memory. */
    *dst = *src;
    memset(&dst->cmd, 0, sizeof(dst->cmd));
    memset(&dst->cmd_stop, 0, sizeof(dst->cmd_stop));
    memset(&dst->cmd_reload, 0, sizeof(dst->cmd_reload));
#define Z(v) memset(&dst->v, 0, sizeof(dst->v))
    Z(after);
    Z(before);
    Z(requires);
    Z(binds_to);
    Z(part_of);
    Z(wants);
    Z(depends_ms);
    Z(requires_mounts_for);
    Z(conflicts);
    Z(on_failure);
    Z(on_success);
    Z(environment);
    Z(environment_file);
    Z(exec_start_pre);
    Z(exec_start_post);
    Z(exec_stop_post);
    Z(runtime_directory);
    Z(state_directory);
    Z(cache_directory);
    Z(logs_directory);
    Z(wanted_by);
    Z(listen_stream);
    Z(listen_datagram);
    Z(on_calendar);
#undef Z
    dst->description = NULL;
    dst->chain_to = NULL;
    dst->exec_start = NULL;
    dst->exec_stop = NULL;
    dst->exec_reload = NULL;
    dst->working_directory = NULL;
    dst->exec_user = NULL;
    dst->exec_group = NULL;
    dst->log_file = NULL;
    dst->pid_file = NULL;
    dst->stdin_file = NULL;
    dst->unit = NULL;
    dst->socket_user = NULL;
    dst->socket_group = NULL;
    dst->service = NULL;

    if ((rc = clone_str(&dst->description, src->description)) != 0 ||
        (rc = clone_str(&dst->chain_to, src->chain_to)) != 0 ||
        (rc = clone_str(&dst->exec_start, src->exec_start)) != 0 ||
        (rc = clone_str(&dst->exec_stop, src->exec_stop)) != 0 ||
        (rc = clone_str(&dst->exec_reload, src->exec_reload)) != 0 ||
        (rc = clone_str(&dst->working_directory, src->working_directory)) != 0 ||
        (rc = clone_str(&dst->exec_user, src->exec_user)) != 0 ||
        (rc = clone_str(&dst->exec_group, src->exec_group)) != 0 ||
        (rc = clone_str(&dst->log_file, src->log_file)) != 0 ||
        (rc = clone_str(&dst->pid_file, src->pid_file)) != 0 ||
        (rc = clone_str(&dst->stdin_file, src->stdin_file)) != 0 ||
        (rc = clone_str(&dst->unit, src->unit)) != 0 ||
        (rc = clone_str(&dst->socket_user, src->socket_user)) != 0 ||
        (rc = clone_str(&dst->socket_group, src->socket_group)) != 0 ||
        (rc = clone_str(&dst->service, src->service)) != 0 ||
        (rc = clone_cmd(&dst->cmd, &src->cmd)) != 0 ||
        (rc = clone_cmd(&dst->cmd_stop, &src->cmd_stop)) != 0 ||
        (rc = clone_cmd(&dst->cmd_reload, &src->cmd_reload)) != 0 ||
        (rc = clone_vec(&dst->after, &src->after)) != 0 ||
        (rc = clone_vec(&dst->before, &src->before)) != 0 ||
        (rc = clone_vec(&dst->requires, &src->requires)) != 0 ||
        (rc = clone_vec(&dst->binds_to, &src->binds_to)) != 0 ||
        (rc = clone_vec(&dst->part_of, &src->part_of)) != 0 ||
        (rc = clone_vec(&dst->wants, &src->wants)) != 0 ||
        (rc = clone_vec(&dst->depends_ms, &src->depends_ms)) != 0 ||
        (rc = clone_vec(&dst->requires_mounts_for,
                        &src->requires_mounts_for)) != 0 ||
        (rc = clone_vec(&dst->conflicts, &src->conflicts)) != 0 ||
        (rc = clone_vec(&dst->on_failure, &src->on_failure)) != 0 ||
        (rc = clone_vec(&dst->on_success, &src->on_success)) != 0 ||
        (rc = clone_vec(&dst->environment, &src->environment)) != 0 ||
        (rc = clone_vec(&dst->environment_file, &src->environment_file)) != 0 ||
        (rc = clone_vec(&dst->exec_start_pre, &src->exec_start_pre)) != 0 ||
        (rc = clone_vec(&dst->exec_start_post, &src->exec_start_post)) != 0 ||
        (rc = clone_vec(&dst->exec_stop_post, &src->exec_stop_post)) != 0 ||
        (rc = clone_vec(&dst->runtime_directory,
                        &src->runtime_directory)) != 0 ||
        (rc = clone_vec(&dst->state_directory, &src->state_directory)) != 0 ||
        (rc = clone_vec(&dst->cache_directory, &src->cache_directory)) != 0 ||
        (rc = clone_vec(&dst->logs_directory, &src->logs_directory)) != 0 ||
        (rc = clone_vec(&dst->wanted_by, &src->wanted_by)) != 0 ||
        (rc = clone_vec(&dst->listen_stream, &src->listen_stream)) != 0 ||
        (rc = clone_vec(&dst->listen_datagram, &src->listen_datagram)) != 0 ||
        (rc = clone_vec(&dst->on_calendar, &src->on_calendar)) != 0) {
        hs_service_config_free(dst);
        return rc;
    }
    return 0;
}
