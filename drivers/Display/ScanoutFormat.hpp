// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include <ScanoutCopy.hpp>

// #128 X5b/X6b, bigsurf-edr-l10r=<slot mask> (bit n = slot n, 0 the panel): with the SGX machine gate open,
// CoreDisplay composes EDR into 'l10r' display surfaces whatever the framebuffer's depth index
// (Display::GetActualSurfaceFormat, 25G241 CoreDisplay 0x7ff805386e66: 'l10r' whenever headroom is requested, EDR is
// enabled and the headroom is at most 5) and sends them to the pipe when its plane lists 'l10r'
// (DisplayPipe::RunGPUDisplayPipe 0x7ff80540cab9-0x7ff80540cb4c: the first format of
// GetTargetPixelFormatSearchList that IOPCapabilities::SupportsPixelFormat accepts; 'l10r' -> 'BGRA'). Apple's
// Ice Lake kext lists 'l10r' on every head, the panel included, and takes each flip's plane format from its surface
// (AppleIntelFramebuffer::setTransactionCaps 0x2e3e6-0x2e3f0, AppleIntelPlane::configurePlane 0x2201-0x2297).
namespace BigSurfDisplay {
// A head in the mask flips 'BGRA' and 'l10r' pins at any depth (the plane takes each pin's format), and its head
// buffer follows the format of what is copied into it (CopyRoute::Switch). A head outside it keeps the depth's rules.
inline bool edrL10rSlot(int mask, unsigned slot) { return slot < 32 && ((unsigned(mask) >> slot) & 1u); }

// How a copy of `format` reaches a head whose head buffer is in `head`. Into: copy into the head buffer. Switch:
// copy into the head's other buffer and put that buffer on the plane in the new format with one blocking plane
// update (setModeFormat of the current mode), so the plane never scans pixels of one encoding as the other: a
// buffer is written in a new format only while it is off the plane, and its format changes in the same commit that
// puts it there. Every copy is a whole frame (bsaccel::copyScanout needs the head's width and height), so the
// switched buffer holds a complete frame. Refuse: Unsupported, a dropped frame counted by the accelerator.
// `follow`: the head buffer may change format (an edr-l10r head at the depth whose buffer is 'BGRA').
enum class CopyRoute { Into, Switch, Refuse };
inline CopyRoute copyRoute(uint32_t format, uint32_t head, bool follow) {
    if (format == head) return CopyRoute::Into;
    if (follow && (format == bsaccel::kBGRA || format == bsaccel::kL10R) && (head == bsaccel::kBGRA || head == bsaccel::kL10R))
        return CopyRoute::Switch;
    return CopyRoute::Refuse;
}
// What the accelerator advertises per head follows bsaccel::kScanoutL10rKey (ScanoutCopy.hpp).
}
