/*
 * Fuzz target: wall-clock formatting.
 *
 * Any 64-bit microsecond stamp must either fail cleanly (returns 0) or produce
 * a string of exactly the returned length that fits HS_CLOCK_STAMP_SIZE.
 * The point is the boundary: extreme timestamps near time_t overflow.
 */
#include "helmsman/compat.h"
#include "helmsman/clock.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char buf[HS_CLOCK_STAMP_SIZE];
    uint64_t usec = 0;
    size_t n;

    if (size >= sizeof(usec))
        memcpy(&usec, data, sizeof(usec));
    else if (size > 0)
        memcpy(&usec, data, size);

    memset(buf, 0xAA, sizeof(buf));
    n = hs_clock_format_realtime(usec, buf, sizeof(buf));

    if (n == 0) {
        /* Allowed: unrepresentable stamp or conversion failure. */
        return 0;
    }
    /* Invariants: NUL-terminated inside the buffer, length matches. */
    if (n >= sizeof(buf))
        abort();
    if (buf[n] != '\0')
        abort();
    if (strlen(buf) != n)
        abort();
    return 0;
}
