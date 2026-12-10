#include "helmsman/compat.h"
#include "helmsman/strerror.h"

#include <stdio.h>
#include <string.h>

/*
 * strerror_r has two incompatible signatures and two return conventions
 * depending on feature macros. strerror itself is not thread-safe, but this
 * program is single-threaded by design (DESIGN 1.4), so the copy below is
 * enough and behaves identically on glibc and musl.
 */
const char *hs_strerror(int err, char *buf, size_t cap)
{
    const char *msg;

    if (!buf || cap == 0)
        return "";
    msg = strerror(err);
    if (!msg)
        msg = "unknown error";
    if (strlen(msg) >= cap) {
        memcpy(buf, msg, cap - 1);
        buf[cap - 1] = '\0';
        return buf;
    }
    memcpy(buf, msg, strlen(msg) + 1);
    return buf;
}
