/*
 * Fuzz the control-line parser. It is the one place where bytes from another
 * process decide what the manager does, so a malformed line must always come
 * back as a refusal with the parser still able to answer the next one.
 */
#include "helmsman/compat.h"
#include "helmsman/control.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    struct hs_ctl_request req;
    char err[96];
    char reply[HS_CTL_LINE_MAX];
    size_t i;
    int rc;

    if (size > HS_CTL_LINE_MAX)
        return 0;

    /* The parser takes an explicit length; feeding it a buffer that is not
     * NUL-terminated is exactly what the socket layer hands it. */
    rc = hs_ctl_parse((const char *)data, size, &req, err, sizeof(err));
    for (i = 0; i < size; i++) {
        if (data[i] == '\0')
            return 0; /* the transport never delivers NUL, skip those */
    }
    if (rc < 0) {
        if (err[0] == '\0' && rc != -ENOSPC)
            abort(); /* a refusal must say why */
        return 0;
    }
    if (req.verb == HS_CTL_UNKNOWN)
        abort();
    /* `status` and `reload` take an argument but also accept none: the
     * property is in the API, not only in the parser's table. */
    if (hs_ctl_verb_needs_arg(req.verb) && !hs_ctl_verb_arg_optional(req.verb) &&
        req.arg[0] == '\0')
        abort();
    if (hs_ctl_verb_needs_rest(req.verb) && !hs_ctl_verb_rest_optional(req.verb) &&
        req.rest[0] == '\0')
        abort();

    /* Replies must fit, and a reply that does not fit must be reported as
     * such rather than truncated. */
    {
        int n = hs_ctl_reply_done(reply, sizeof(reply), req.id,
                                  req.arg[0] ? req.arg : "ok");

        if (n <= 0 || (size_t)n >= sizeof(reply))
            abort();
        if (reply[n - 1] != '\n')
            abort();
        if (memchr(reply, '\0', (size_t)n) != NULL)
            abort();
    }
    return 0;
}
