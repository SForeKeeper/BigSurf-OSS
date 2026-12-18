#ifndef NVMTL_KEEP_IDENTITY_H
#define NVMTL_KEEP_IDENTITY_H
#include <IOSurface/IOSurface.h>
#include <stdint.h>
#include <string.h>

// Diagnostic metadata only. No port, use count, or object reference survives the call.
static inline uint64_t nvmtl_keep_identity(IOSurfaceRef surface, uint64_t session, uint64_t offer) {
    const CFStringRef key = CFSTR("org.bigsurf.metal.keep-identity-v1");
    uint64_t tag[2] = {0};
    CFTypeRef value = IOSurfaceCopyValue(surface, key);
    if (value && CFGetTypeID(value) == CFDataGetTypeID() && CFDataGetLength(value) == sizeof(tag))
        memcpy(tag, CFDataGetBytePtr(value), sizeof(tag));
    if (value) CFRelease(value);
    if (tag[0] == session && tag[1]) return tag[1];
    if (!offer) return 0;
    const uint64_t proposed[] = { session, offer };
    CFDataRef encoded = CFDataCreate(NULL, (const UInt8 *)proposed, sizeof(proposed));
    if (!encoded) return 0;
    IOSurfaceSetValue(surface, key, encoded);
    CFRelease(encoded);
    // The API returns void. Verify a writable metadata path before trusting a drop.
    return nvmtl_keep_identity(surface, session, 0);
}
#endif
