/* Zeroed allocation, and the seam that lets tests make it fail. */
#ifndef HELMSMAN_ALLOC_H
#define HELMSMAN_ALLOC_H

#include "helmsman/compat.h"

/*
 * Every internal allocation goes through here instead of calloc(). The
 * indirection exists because allocation-failure paths are otherwise
 * untestable: link-time interposition (--wrap) is silently defeated by LTO and
 * by the optimiser folding a constant-size calloc into malloc+memset, and a
 * test that cannot make allocation fail proves nothing about -ENOMEM.
 *
 * NULL restores plain calloc().
 */
typedef void *(*hs_alloc_fn)(size_t size);

void hs_alloc_set_override(hs_alloc_fn fn);

/* Returns zeroed memory, or NULL with errno = ENOMEM. */
void *hs_alloc(size_t size);

#endif /* HELMSMAN_ALLOC_H */
