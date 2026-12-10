/* Environment assignments, checked in one place.
 *
 * A unit's Environment= and a control client's setenv are two doors into the
 * same environment; they must refuse the same things, or a variable that works
 * in one place silently changes meaning in the other.
 */
#ifndef HELMSMAN_ENV_H
#define HELMSMAN_ENV_H

#include "helmsman/compat.h"

#define HS_ENV_NAME_MAX 64
#define HS_ENV_VALUE_MAX 256
#define HS_ENV_MAX 64

/* POSIX name: letters, digits and '_', not starting with a digit, under
 * HS_ENV_NAME_MAX bytes. `name` need not be NUL-terminated. */
bool hs_env_name_ok(const char *name, size_t len);

/* Whole "NAME=VALUE". On refusal returns false and points *why at a static
 * reason ("the name is empty", "the value is too long", ...). */
bool hs_env_assignment_ok(const char *entry, const char **why);

#endif /* HELMSMAN_ENV_H */
