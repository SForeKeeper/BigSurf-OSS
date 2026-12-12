/* SPDX-License-Identifier: MIT */
#include "bva_iosurface.h"
#include <unistd.h>
static void hold(void *p)
{
    bva_iosurface *s = p;
    CFRetain(s->surface);
    IOSurfaceIncrementUseCount(s->surface);
}
static int wait_source(void *p)
{
    bva_iosurface *s = p;
    return !s->wait_producer || s->wait_producer(s->producer);
}
static int lock_source(void *p)
{
    return IOSurfaceLock(((bva_iosurface *)p)->surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess;
}
static int describe(void *p, bva_layout *l)
{
    IOSurfaceRef s = ((bva_iosurface *)p)->surface;
    uint32_t f = IOSurfaceGetPixelFormat(s);
    size_t planes = IOSurfaceGetPlaneCount(s);
    if (f == 0x34323076u && planes == 2) { /* CoreVideo '420v': video-range NV12 */
        l->fourcc = VA_FOURCC_NV12;
        l->planes = 2;
    } else if (f == 0x42475241u && planes == 0) { /* CoreVideo 'BGRA' */
        l->fourcc = VA_FOURCC_BGRA;
        l->planes = 1;
    } else return -1;
    size_t w = IOSurfaceGetWidth(s), h = IOSurfaceGetHeight(s);
    if (w > UINT32_MAX || h > UINT32_MAX) return -1;
    l->base = (uintptr_t)IOSurfaceGetBaseAddress(s);
    l->size = IOSurfaceGetAllocSize(s);
    l->page_size = (size_t)sysconf(_SC_PAGESIZE);
    /* CoreVideo's allocation size can end inside the last mapped page. XNU's
     * IOMemoryDescriptor mapping rounds size+pageOffset to whole pages (pinned
     * iokit/Kernel/IOMemoryDescriptor.cpp, memoryReferenceMap). This retained
     * IOSurface owns those pages. Keep logical size for image bounds: mapped
     * tail bytes never supply additional backing rows.
     */
    if (l->page_size < 4096 || (l->page_size & (l->page_size - 1)) ||
        l->size > SIZE_MAX - (l->page_size - 1)) return -1;
    l->mapped_size = (l->size + l->page_size - 1) & ~(l->page_size - 1);
    l->width = (uint32_t)w;
    l->height = (uint32_t)h;
    for (unsigned i = 0; i < l->planes; ++i) {
        uintptr_t addr = (uintptr_t)(planes ? IOSurfaceGetBaseAddressOfPlane(s, i) : IOSurfaceGetBaseAddress(s));
        if (addr < l->base || addr - l->base >= l->size) return -1;
        l->offset[i] = addr - l->base;
        l->pitch[i] = planes ? IOSurfaceGetBytesPerRowOfPlane(s, i) : IOSurfaceGetBytesPerRow(s);
        if (planes && (IOSurfaceGetWidthOfPlane(s, i) != w / (i ? 2 : 1) ||
                       IOSurfaceGetHeightOfPlane(s, i) != h / (i ? 2 : 1))) return -1;
    }
    return 0;
}
static void unlock_source(void *p)
{
    IOSurfaceUnlock(((bva_iosurface *)p)->surface, kIOSurfaceLockReadOnly, NULL);
}
static void drop(void *p)
{
    IOSurfaceRef s = ((bva_iosurface *)p)->surface;
    IOSurfaceDecrementUseCount(s);
    CFRelease(s);
}
const bva_source_ops bva_iosurface_ops = {hold, wait_source, lock_source, describe, unlock_source, drop};
