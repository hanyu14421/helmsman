/* strerror without the strerror_r dialect problem (DESIGN 3.2). */
#ifndef HELMSMAN_STRERROR_H
#define HELMSMAN_STRERROR_H

#include "helmsman/compat.h"

/*
 * Copy the description of `err` into `buf` and return it. The result is always
 * a NUL-terminated string, even if `buf` is too small for the full text.
 * `buf` may not be NULL and `cap` must be > 0.
 */
const char *hs_strerror(int err, char *buf, size_t cap);

#endif /* HELMSMAN_STRERROR_H */
