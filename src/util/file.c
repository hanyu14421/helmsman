#include "helmsman/compat.h"
#include "helmsman/file.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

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

int hs_write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;

    while (len > 0) {
        ssize_t n = write(fd, p, len);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (n == 0)
            return -EIO;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}
