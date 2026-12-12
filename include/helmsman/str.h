/* String helpers. Allocation goes through the seam in alloc.h. */
#ifndef HELMSMAN_STR_H
#define HELMSMAN_STR_H

#include "helmsman/compat.h"
#include "helmsman/unit.h"

/* Copies up to `n` bytes, stops at the first NUL. NULL on ENOMEM. */
char *hs_strdup(const char *s);
char *hs_strndup(const char *s, size_t n);

/* Trim ASCII whitespace in place; returns the new start (may move right). */
char *hs_str_ltrim(char *s);
void hs_str_rtrim(char *s);

/* A name the manager will build a path from: relative, every component
 * non-empty and neither "." nor "..", and no ':' or control characters.
 * "." is the one that matters -- it names the root itself, and the runtime
 * teardown walks down from there -- so it is refused rather than trimmed. */
bool hs_relpath_ok(const char *name);

/** Takes ownership of `s` (a malloc'd string). Leaves vec untouched on failure. */
int hs_strvec_push(struct hs_strvec *vec, char *s);
/* Copies `s`. Returns 0 or -ENOMEM. */
int hs_strvec_push_dup(struct hs_strvec *vec, const char *s);
void hs_strvec_clear(struct hs_strvec *vec);

#endif /* HELMSMAN_STR_H */
