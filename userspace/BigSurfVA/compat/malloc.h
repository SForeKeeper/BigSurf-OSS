/*
 * BigSurfVA compat (#450 E2): <malloc.h> for Darwin, found through -idirafter so an SDK header would win.
 * media-driver includes it for memalign() (mos_utilities_specific.h: _aligned_malloc -> memalign). Darwin has
 * posix_memalign only; the memory is released with free() as on Linux.
 */
#ifndef BIGSURF_VA_COMPAT_MALLOC_H
#define BIGSURF_VA_COMPAT_MALLOC_H
#include <stdlib.h>
#include <malloc/malloc.h>
static inline void *memalign(size_t alignment, size_t size)
{
    void *p = NULL;
    if (alignment < sizeof(void *))
        alignment = sizeof(void *);
    return posix_memalign(&p, alignment, size) ? NULL : p;
}
#endif
