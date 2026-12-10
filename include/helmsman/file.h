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

#endif /* HELMSMAN_FILE_H */
