#ifndef BSV_PICTURE_H
#define BSV_PICTURE_H

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/stat.h>
#include <time.h>

// #963: VideoToolbox's decoder and WindowServer run in different processes.
// Store a single value so readers never combine fields from two pictures.
#define BSV_PICTURE_KEY CFSTR("org.bigsurf.video.picture.v1")
#define BSV_PICTURE_REQUEST "/tmp/nvmtl-video-order-request"
typedef struct {
    uint32_t pid, session, epoch, sample;
    int64_t pts_us;
    uint32_t seed, reserved;
} bsv_picture;

static inline int bsv_picture_requested(void)
{
    static _Atomic uint64_t next;
    static _Atomic int enabled;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t deadline = atomic_load_explicit(&next, memory_order_relaxed);
    if (now >= deadline && atomic_compare_exchange_strong_explicit(&next, &deadline, now + 250000000,
            memory_order_relaxed, memory_order_relaxed)) {
        struct stat request;
        const int fresh = !stat(BSV_PICTURE_REQUEST, &request) && time(NULL) - request.st_mtime < 75;
        atomic_store_explicit(&enabled, fresh, memory_order_relaxed);
    }
    return atomic_load_explicit(&enabled, memory_order_relaxed);
}

static inline void bsv_picture_publish(IOSurfaceRef surface, const bsv_picture *picture)
{
    CFDataRef data = CFDataCreate(NULL, (const UInt8 *)picture, sizeof(*picture));
    if (!data) return;
    IOSurfaceSetValue(surface, BSV_PICTURE_KEY, data);
    CFRelease(data);
}

static inline int bsv_picture_read(IOSurfaceRef surface, bsv_picture *picture)
{
    CFTypeRef value = IOSurfaceCopyValue(surface, BSV_PICTURE_KEY);
    if (!value) return 0;
    const int valid = CFGetTypeID(value) == CFDataGetTypeID() && CFDataGetLength(value) == sizeof(*picture);
    if (valid) CFDataGetBytes(value, CFRangeMake(0, sizeof(*picture)), (UInt8 *)picture);
    CFRelease(value);
    return valid;
}

#endif
