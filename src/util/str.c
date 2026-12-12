#include "helmsman/compat.h"
#include "helmsman/str.h"
#include "helmsman/unit.h"

#include "core/alloc.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

char *hs_strndup(const char *s, size_t n)
{
    size_t len = 0;
    char *copy;

    if (!s)
        return NULL;
    while (len < n && s[len] != '\0')
        len++;
    copy = hs_alloc(len + 1);
    if (!copy) {
        errno = ENOMEM;
        return NULL;
    }
    memcpy(copy, s, len);
    copy[len] = '\0';
    return copy;
}

char *hs_strdup(const char *s)
{
    return s ? hs_strndup(s, strlen(s)) : NULL;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

char *hs_str_ltrim(char *s)
{
    while (*s != '\0' && is_space(*s))
        s++;
    return s;
}

void hs_str_rtrim(char *s)
{
    size_t len = strlen(s);

    while (len > 0 && is_space(s[len - 1]))
        len--;
    s[len] = '\0';
}

bool hs_relpath_ok(const char *name)
{
    const char *p;

    if (!name || name[0] == '\0' || name[0] == '/')
        return false;
    for (p = name; ; ) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        size_t i;

        if (len == 0)
            return false; /* "a//b" or a trailing slash */
        if (len == 1 && p[0] == '.')
            return false; /* "." is the root itself */
        if (len == 2 && p[0] == '.' && p[1] == '.')
            return false;
        for (i = 0; i < len; i++) {
            unsigned char c = (unsigned char)p[i];

            /* ':' separates the directories in $RUNTIME_DIRECTORY, and a
             * control character would split the environment entry it becomes. */
            if (c == ':' || c < 0x20 || c == 0x7f)
                return false;
        }
        if (!slash)
            break;
        p = slash + 1;
    }
    return true;
}

int hs_strvec_push_dup(struct hs_strvec *vec, const char *s)
{
    char *copy = hs_strdup(s);

    if (!copy)
        return -ENOMEM;
    if (hs_strvec_push(vec, copy) != 0) {
        free(copy);
        return -ENOMEM;
    }
    return 0;
}

int hs_strvec_push(struct hs_strvec *vec, char *s)
{
    char **grown;

    if (vec->len % 8 == 0) {
        size_t cap = vec->len + 8;
        grown = hs_alloc(cap * sizeof(*grown));
        if (!grown) {
            errno = ENOMEM;
            return -ENOMEM;
        }
        if (vec->items) {
            memcpy(grown, vec->items, vec->len * sizeof(*grown));
            free(vec->items);
        }
        vec->items = grown;
    }
    vec->items[vec->len++] = s;
    return 0;
}

void hs_strvec_clear(struct hs_strvec *vec)
{
    size_t i;

    if (!vec)
        return;
    for (i = 0; i < vec->len; i++)
        free(vec->items[i]);
    free(vec->items);
    vec->items = NULL;
    vec->len = 0;
}
