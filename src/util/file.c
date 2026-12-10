#include "helmsman/compat.h"
#include "helmsman/file.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

char *hs_file_read(const char *path, size_t max, size_t *len)
{
    FILE *f;
    char *buf;
    size_t n;

    if (!path || !len)
        return NULL;
    f = fopen(path, "rb");
    if (!f)
        return NULL;
    buf = malloc(max + 1);
    if (!buf) {
        (void)fclose(f);
        errno = ENOMEM;
        return NULL;
    }
    n = fread(buf, 1, max + 1, f);
    if (ferror(f)) {
        (void)fclose(f);
        free(buf);
        errno = EIO;
        return NULL;
    }
    (void)fclose(f);
    if (n > max) {
        free(buf);
        errno = EFBIG;
        return NULL;
    }
    buf[n] = '\0';
    *len = n;
    return buf;
}
