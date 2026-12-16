/*
 * Delegating cgroup controllers, in the two steps that do not need a kernel:
 * turning the contents of cgroup.controllers into the line
 * cgroup.subtree_control wants, and keeping whatever a kernel accepts when it
 * refuses that line as a whole.
 *
 * The write itself is the caller's, as a function: the stage passes one that
 * opens the file. That is what makes this testable without a mount, and it is
 * also the truth of the two files -- one is read, the other is written, and
 * between them there is nothing but names.
 */
#include "helmsman/compat.h"
#include "helmsman/strerror.h"
#include "helmsman/log.h"

#include <string.h>

#include "internal.h"

static bool is_blank(char c)
{
    return c == ' ' || c == '\n' || c == '\t' || c == '\r';
}

size_t hs_boot_cg_wanted(const char *list, char *out, size_t cap, size_t used)
{
    const char *p;

    if (!list || !out || used >= cap)
        return used;
    p = list;
    while (*p) {
        const char *start;
        size_t n;

        if (is_blank(*p)) {
            p++;
            continue;
        }
        start = p;
        while (*p && !is_blank(*p))
            p++;
        n = (size_t)(p - start);
        /* Space, the '+' and the terminator: a name that does not fit whole is
         * dropped rather than cut, because half a controller name is a name
         * the kernel will reject for us with a worse message. */
        if (used + n + 3 > cap)
            break;
        if (used > 0)
            out[used++] = ' ';
        out[used++] = '+';
        memcpy(out + used, start, n);
        used += n;
    }
    return used;
}

size_t hs_boot_cg_delegate(const char *wanted, hs_cg_write_fn write, void *user,
                           char *effective, size_t cap)
{
    size_t used = 0;
    size_t off;
    int rc;

    if (!wanted || !*wanted || !write || !effective || cap == 0)
        return 0;
    rc = write(user, wanted);
    if (rc == 0) {
        size_t n = strlen(wanted);

        /* The caller's buffer is its own promise: reporting half the line
         * would read as "the kernel took half", which is a different claim. */
        if (n + 1 > cap)
            return 0;
        memcpy(effective, wanted, n);
        effective[n] = '\0';
        return n;
    }
    /* One controller the kernel will not enable for this subtree (cpuset on a
     * root with no cpus assigned yet is the usual one) must not cost us the
     * others: retry them one at a time and keep what works. */
    hs_log_errno(HS_LOG_WARN, -rc,
                 "boot S5.3: cannot enable every controller at once");
    off = 0;
    while (wanted[off]) {
        char one[64];
        size_t n = 0;
        int r;

        while (wanted[off + n] && wanted[off + n] != ' ')
            n++;
        /* A token, not the rest of the line: the write takes a string, and
         * "the rest of it" would ask the kernel for every controller after
         * this one a second time. */
        if (n >= sizeof(one))
            n = sizeof(one) - 1;
        memcpy(one, wanted + off, n);
        one[n] = '\0';
        /* The token already carries its '+'. */
        r = write(user, one);
        if (r != 0) {
            hs_log_errno(HS_LOG_WARN, -r,
                         "boot S5.3: controller %s refused", one);
        } else if (used + n + 2 <= cap) {
            if (used > 0)
                effective[used++] = ' ';
            memcpy(effective + used, one, n);
            used += n;
        }
        off += n;
        if (!wanted[off])
            break;
        off++; /* the space between two tokens */
    }
    effective[used] = '\0';
    return used;
}
