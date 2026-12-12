/* Monotonic and wall-clock time. */
#ifndef HELMSMAN_CLOCK_H
#define HELMSMAN_CLOCK_H

#include "helmsman/compat.h"

/* Milliseconds since boot, CLOCK_MONOTONIC. Never affected by time changes. */
uint64_t hs_clock_monotonic_msec(void);

/* Microseconds since the epoch, CLOCK_REALTIME. */
uint64_t hs_clock_realtime_usec(void);

/*
 * Format a realtime stamp as 2026-12-10T17:43:02.123456+08:00.
 * Needs at least HS_CLOCK_STAMP_SIZE bytes. Returns the number of characters
 * written (excluding the terminator), or 0 if the buffer is too small.
 */
#define HS_CLOCK_STAMP_SIZE 40
size_t hs_clock_format_realtime(uint64_t usec, char *buf, size_t cap);

/*
 * Test seam. Tests install a virtual clock so timer behaviour is asserted
 * without sleeping and without flakiness. NULL restores CLOCK_MONOTONIC.
 * This exists because a PID 1 whose scheduling can only be verified by
 * sleeping is a PID 1 nobody can verify.
 */
void hs_clock_set_monotonic_hook(uint64_t (*hook)(void));

/*
 * The same seam for CLOCK_REALTIME. A calendar trigger is a wall-clock
 * promise, and the one thing a test cannot do on an ordinary machine is move
 * that clock; this hook is how the jump, the step back and the timezone
 * change are exercised for real. NULL restores CLOCK_REALTIME.
 */
void hs_clock_set_realtime_hook(uint64_t (*hook)(void));

/* Convert a struct tm to days since 1970-01-01, proleptic Gregorian. */
long long hs_clock_days_from_civil(int year, unsigned month, unsigned day);

#endif /* HELMSMAN_CLOCK_H */
