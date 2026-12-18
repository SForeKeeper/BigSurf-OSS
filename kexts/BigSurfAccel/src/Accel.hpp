// BigSurfAccel kext, D3.3 (#99): headless accelerator + AGDC. Shared by every unit of src/.
//
// Headless: no display pipe work, no framebuffer calls, no register or PCI configuration access of our
// own. Discovery metadata is published only after the claimed provider and family start succeed.
// Every pure slot is a no-op or a refusal
// whose return type and value were checked against Apple's 25G241 implementations.
#pragma once

#ifndef BIGSURF_ACCEL_KEXT
#error "build with -DBIGSURF_ACCEL_KEXT=1 (tools/build-accel.py)"
#endif

#include <IOKit/IOLib.h>
#include "BigSurfAccelClasses.hpp"

#define BSACCEL_LOG(fmt, ...) IOLog("BigSurfAccel: " fmt "\n", ##__VA_ARGS__)

// True when D3.4's handshake has set bigsurfxe-claimed = true on the provider (the personalities match
// on it as well; start() checks again so a hand-made match cannot start us).
static inline bool bsaccelClaimed(IOService *provider)
{
    return provider && provider->getProperty(BIGSURF_ACCEL_CLAIM_KEY) == kOSBooleanTrue;
}
