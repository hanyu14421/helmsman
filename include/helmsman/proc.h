/*
 * Process spawning: fork, exec, and telling the difference between "it is
 * running" and "the exec failed".
 *
 * The error pipe is the point. fork() succeeding means a clone of us exists;
 * it does not mean the program started. A child that writes errno into a
 * close-on-exec pipe gives the parent a synchronous answer: EOF means the exec
 * happened, four bytes means it did not, and the service never reaches
 * "started" carrying a lie.
 */
#ifndef HELMSMAN_PROC_H
#define HELMSMAN_PROC_H

#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include <sys/types.h>

#define HS_EXEC_MAX_ARGS 32

/*
 * Spawn the program described by cfg. On success *pid_out is the child and it
 * has exec'd (or is about to; the error pipe has already told us). On failure
 * returns a negative errno and reaps the child if one was created.
 *
 * `name` is only used for diagnostics. `manager_env` is the outermost
 * NAME=VALUE layer (may be NULL); the unit's own Environment= is applied on
 * top of it, so a unit file always wins over a control client.
 */
int hs_proc_spawn(const struct hs_service_config *cfg, const char *name,
                  const struct hs_strvec *manager_env, pid_t *pid_out);

/*
 * Split an ExecStart value into argv. Arguments are separated by whitespace;
 * quoting is not supported yet and the loader warns when it sees a quote.
 * Returns the argument count, or -EINVAL for an empty or oversized command.
 * `buf` is modified in place and must stay alive as long as argv is used.
 */
int hs_proc_split(const char *command, char *buf, size_t cap,
                  const char *argv[], size_t max_args);

#endif /* HELMSMAN_PROC_H */
