/*
 * One spelling for paths that become names.
 *
 * A mount point is an identity: /srv/data and srv-data.mount have to be the
 * same fact written twice, because the unit name is what Requires= and
 * Wants= refer to. The cgroup leaf name is the same problem one level down --
 * a unit name that has to survive as a directory entry. Both go through this
 * function so there is one escape dialect in the tree, not two (DESIGN 10.5:
 * faro kept systemd's \x20 in mounts and its own in cgroups, and had to
 * implement two decoders the day anything had to be looked up by path).
 */
#include "helmsman/install.h"
#include "helmsman/unit.h"

#include "helmsman/compat.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* Characters that survive as themselves. Deliberately narrow: a name that
 * only ever contains these needs no decoding to be read by a human, and
 * everything else is visible as an escape rather than guessed at by the
 * kernel, the shell, or the next reader. */
static bool plain(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '@' ||
           c == '-';
}

bool hs_unit_name_escape(const char *path, char *buf, size_t cap)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    size_t o = 0;

    if (!path || !buf || cap == 0)
        return false;
    /* The leading slash is the root every absolute path shares; it is not
     * part of the name. Everything after it is, with '/' as '-'. */
    i = (path[0] == '/') ? 1 : 0;
    for (; path[i] != '\0'; i++) {
        unsigned char c = (unsigned char)path[i];

        if (c == '/') {
            if (o + 1 >= cap)
                return false;
            buf[o++] = '-';
        } else if (plain(c)) {
            if (o + 1 >= cap)
                return false;
            buf[o++] = (char)c;
        } else {
            if (o + 3 >= cap)
                return false;
            buf[o++] = '%';
            buf[o++] = hex[c >> 4];
            buf[o++] = hex[c & 0xf];
        }
    }
    buf[o] = '\0';
    /* An empty result is not a name: it would be ".mount". */
    return o > 0;
}
