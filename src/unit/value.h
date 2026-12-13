/*
 * The four scalar spellings a unit file uses: a boolean, a duration, an
 * integer, a file mode. They live apart from load.c because they are pure
 * functions about text, and because the loader is at the line limit.
 */
#ifndef HELMSMAN_UNIT_VALUE_H
#define HELMSMAN_UNIT_VALUE_H

#include <stdbool.h>
#include <stdint.h>

/* true/yes/on/1 and false/no/off/0. */
bool hs_value_bool(const char *text, bool *out);

/* "5", "5s", "1min 30s", "500ms": milliseconds, capped at a year. */
bool hs_value_duration_ms(const char *text, uint64_t *out);

/* A decimal integer in [-1000000, 1000000]. */
bool hs_value_int(const char *text, long *out);

/* An octal mode such as 0660, up to 07777. `true` and `false` are the
 * boolean spelling SocketMode= had before it took a mode. */
bool hs_value_mode(const char *text, unsigned *out);

/* A resource limit: a positive decimal, or "infinity" (stored as UINT64_MAX).
 * Zero is rejected: it is a process with nothing left to write its log to. */
bool hs_value_limit(const char *text, uint64_t *out);

#endif /* HELMSMAN_UNIT_VALUE_H */
