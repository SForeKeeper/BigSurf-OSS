// Kernel-only surface write-fence wait contract shared with the BigSurfXe DRM nub.
#pragma once
#include <stdint.h>

namespace bsaccel {
constexpr uint32_t kSurfaceWaitVersion = 2;  // #676: version 2 adds identity
constexpr const char *kSurfaceWaitArmSelector = "bsxeSurfaceWaitArm";  // a = BsxeSurfaceWait *
constexpr const char *kSurfaceWaitEndSelector = "bsxeSurfaceWaitEnd";  // a = BsxeSurfaceWait::wait
enum : uint32_t { kSurfaceNoFence = 0, kSurfaceSignaled = 1, kSurfaceArmed = 2 };
struct BsxeSurfaceWait {
    uint32_t version;       // in
    uint32_t surface;       // in: IOSurfaceID
    uint64_t identity;      // in: this IOSurface's identity (its pointer): a reused ID does not inherit a fence
    void (*fn)(void *ctx);  // in: called once when the fence signals; thread context, a mutex held
    void *ctx;              // in
    uint32_t state;         // out: kSurfaceNoFence, kSurfaceSignaled or kSurfaceArmed
    uint32_t pad;
    void *wait;             // out: set when armed; pass to the End selector exactly once
};
}
