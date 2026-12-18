/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#pragma once
#include "IOAccelSurface.h"
#include "iofam_types.h"
enum { kIOAccelLegacySurfaceSize = 0x13b0 };
class IOAccelLegacySurface : public IOAccelSurface {
    OSDeclareDefaultStructors(IOAccelLegacySurface);
public:
    // BigSurf: 25G241 calls this pure slot (2632) with eight arguments from IOAccelLegacySurface::submit_swap
    // (0x1586f) and submit_scanout_swap (0x154ab): event (this+0x10e8), source buffer, destination
    // (framebuffer resource or buffer), this+0x1350, swap flags, framebuffer index, 0, and a per-framebuffer
    // pointer. No 25G241 binary names it; WTL's 4-argument setSyncCommand did not match.
    virtual void submitSwapBlit(IOAccelEvent*, IOAccelResource2*, IOAccelResource2*, void*, unsigned int, unsigned int, unsigned int, void*) = 0;
    virtual void didSubmitSwap(unsigned int, unsigned int);
    virtual bool isBackBufferReady(unsigned int);
    virtual void submitCopyForward(IOAccelEvent*, unsigned int, IOAccelResource2*, IOAccelResource2*, IOAccelBounds const*, unsigned int);
    virtual void submitUpdate(unsigned int, IOAccelBounds*, unsigned int);
    virtual void pickPresentType(unsigned int);
    virtual void _pure335() = 0;
private:
    uint8_t _opaque[kIOAccelLegacySurfaceSize - sizeof(IOAccelSurface)];
};
static_assert(sizeof(IOAccelLegacySurface) == kIOAccelLegacySurfaceSize, "IOAccelLegacySurface must be 0x13b0 bytes");
