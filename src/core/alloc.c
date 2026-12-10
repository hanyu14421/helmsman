#include "helmsman/compat.h"

#include "alloc.h"

#include <errno.h>
#include <stdlib.h>

static hs_alloc_fn alloc_override;

void hs_alloc_set_override(hs_alloc_fn fn)
{
    alloc_override = fn;
}

void *hs_alloc(size_t size)
{
    if (alloc_override)
        return alloc_override(size);
    return calloc(1, size);
}
