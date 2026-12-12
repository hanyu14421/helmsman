/* Reading a whole file, bounded. Shared by helmsman-check and the dev mode. */
#ifndef HELMSMAN_FILE_H
#define HELMSMAN_FILE_H

#include "helmsman/compat.h"

/*
 * Returns a NUL-terminated buffer of `len` bytes (plus the terminator), or
 * NULL with errno set: ENOMEM, EIO on a read error, EFBIG when the file is
 * larger than `max` bytes, or whatever open() said.
 */
char *hs_file_read(const char *path, size_t max, size_t *len);

/*
 * Writes all of `len` bytes or returns -errno. Retries EINTR and short
 * writes; a write that makes no progress is -EIO rather than a loop -- "the
 * kernel accepted nothing" is a fact about the file, not about patience.
 * Callers that append to a file they can also read may want to roll back to
 * their starting offset on failure (stage.c does).
 */
int hs_write_all(int fd, const void *buf, size_t len);

#endif /* HELMSMAN_FILE_H */
