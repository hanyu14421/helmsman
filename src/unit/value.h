/*
 * The four scalar spellings a unit file uses: a boolean, a duration, an
 * integer, a file mode. They live apart from load.c because they are pure
 * functions about text, and because the loader is at the line limit.
 */
#ifndef HELMSMAN_UNIT_VALUE_H
#define HELMSMAN_UNIT_VALUE_H

#include <stdbool.h>
#include <stdint.h>

#include "helmsman/graph.h"
#include "helmsman/unit.h"

/* true/yes/on/1 and false/no/off/0. */
bool hs_value_bool(const char *text, bool *out);

/* "5", "5s", "1min 30s", "500ms": milliseconds, capped at a year. */
bool hs_value_duration_ms(const char *text, uint64_t *out);

/* A decimal integer in [-1000000, 1000000]. */
bool hs_value_int(const char *text, long *out);

/* An octal mode such as 0660, up to 07777. `true` and `false` are the
 * boolean spelling SocketMode= had before it took a mode. */
bool hs_value_mode(const char *text, unsigned *out);

/* A resource limit: a non-negative decimal, or "infinity" (stored as
 * HS_LIMIT_INFINITY). Zero is a real value here -- LimitCORE=0 is how a unit
 * says "no core file" -- so "not set" is a separate marker, HS_LIMIT_UNSET. */
bool hs_value_limit(const char *text, int64_t *out);

/* A unit name: non-empty, no '/', not starting with '.' or '@', and short
 * enough for the graph. One spelling for every field that names a unit --
 * Requires=, Conflicts=, OnFailure=, Chain-to=, a socket's Service= -- because
 * a name that one key accepts and another refuses is a typo that surfaces at
 * lookup time, where the line number is gone. */
bool hs_value_unit_name_ok(const char *name);

/* Refuse the spellings this manager cannot mean: a leading '-' (error), "%%"
 * (error), and a single "%x" / "$x" (warning: it is an ordinary argument here,
 * and systemd would have expanded it). `lineno` is always 0 -- these run after
 * the section walk, where the line is no longer known; the key name is what
 * the operator needs. */
void hs_unit_check_dialect(const char *key, const char *line,
                           struct hs_diag_list *diags);

/* The same over one list key's lines (ExecStartPre= and friends). */
void hs_unit_check_lines(const char *key, const struct hs_strvec *vec,
                         struct hs_diag_list *diags);

/* True when this field's value is a list of unit names. */
bool hs_field_names_units(const struct hs_field *field);

#endif /* HELMSMAN_UNIT_VALUE_H */
