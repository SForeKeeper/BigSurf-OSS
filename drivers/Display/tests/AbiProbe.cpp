// SPDX-License-Identifier: MIT
// Compile to assembly with the candidate's exact x86_64 kernel options.
// On this Itanium ABI each virtual member pointer is {8*slot+1, adjustment}.
#include "../BigSurfFramebuffer.hpp"
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include <stddef.h>
static_assert(sizeof(IOGraphicsDevice)==0x88,"exact IOGraphicsDevice size");
static_assert(sizeof(IOFramebuffer)==0x1d0,"exact IOFramebuffer size");
static_assert(sizeof(PE_Video)==0x90,"exact PE_Video size");
static_assert(offsetof(PE_Video,v_baseAddr)==0x00,"console base");
static_assert(offsetof(PE_Video,v_rowBytes)==0x08,"console rowBytes");
static_assert(offsetof(PE_Video,v_width)==0x10,"console width");
static_assert(offsetof(PE_Video,v_height)==0x18,"console height");
static_assert(offsetof(PE_Video,v_depth)==0x20,"console depth");
static_assert(offsetof(PE_Video,v_display)==0x28,"console display");
static_assert(offsetof(PE_Video,v_pixelFormat)==0x30,"console format");
static_assert(offsetof(PE_Video,v_offset)==0x70,"console offset");
static_assert(offsetof(PE_Video,v_length)==0x78,"console length");
static_assert(offsetof(PE_Video,v_rotate)==0x80,"console rotation");
static_assert(offsetof(PE_Video,v_scale)==0x81,"console scale");
static_assert(offsetof(PE_Video,reserved2)==0x88,"console reserved2");
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
// A separate derived type accesses the actual protected SDK declarations.
// Emitted constants are compared with release DWARF by the runner.
struct FramebufferLayoutProbe : IOFramebuffer {
    static constexpr size_t frameBufferOffset() { return __builtin_offsetof(FramebufferLayoutProbe,fFrameBuffer); }
    static constexpr size_t vramMapOffset() { return __builtin_offsetof(FramebufferLayoutProbe,fVramMap); }
    static constexpr size_t vramOffsetOffset() { return __builtin_offsetof(FramebufferLayoutProbe,fVramMapOffset); }
};
#pragma clang diagnostic pop
extern "C" {
__attribute__((used,visibility("default"))) unsigned long offset_fFrameBuffer=FramebufferLayoutProbe::frameBufferOffset();
__attribute__((used,visibility("default"))) unsigned long offset_fVramMap=FramebufferLayoutProbe::vramMapOffset();
__attribute__((used,visibility("default"))) unsigned long offset_fVramMapOffset=FramebufferLayoutProbe::vramOffsetOffset();
#define SLOT(name) __attribute__((used,visibility("default"))) auto slot_##name=&BigSurfIntelFramebuffer::name
SLOT(probe);
SLOT(start);
SLOT(stop);
SLOT(free);
SLOT(enableController);
SLOT(isConsoleDevice);
SLOT(getApertureRange);
SLOT(getVRAMRange);
SLOT(getPixelFormats);
SLOT(getDisplayModeCount);
SLOT(getDisplayModes);
SLOT(getInformationForDisplayMode);
SLOT(getPixelFormatsForDisplayMode);
SLOT(getPixelInformation);
SLOT(getCurrentDisplayMode);
SLOT(setStartupDisplayMode);
SLOT(getStartupDisplayMode);
SLOT(setDisplayMode);
SLOT(connectFlags);
SLOT(registerForInterruptType);
__attribute__((used,visibility("default"))) auto slot_unregisterInterrupt=
    static_cast<IOReturn (BigSurfIntelFramebuffer::*)(void *)>(&BigSurfIntelFramebuffer::unregisterInterrupt);
SLOT(setInterruptState);
SLOT(getAttribute);
SLOT(setAttribute);
SLOT(getConnectionCount);
SLOT(getAttributeForConnection);
SLOT(setAttributeForConnection);
#undef SLOT
__attribute__((used,visibility("default"))) auto slot_getConsoleInfo=&IOPlatformExpert::getConsoleInfo;
// #36 R2-B early redirect (EarlyService.cpp): console base change and the
// GPU nub's device-memory array.
__attribute__((used,visibility("default"))) auto slot_setConsoleInfo=&IOPlatformExpert::setConsoleInfo;
__attribute__((used,visibility("default"))) auto slot_getDeviceMemoryCount=&IOService::getDeviceMemoryCount;
__attribute__((used,visibility("default"))) auto slot_getDeviceMemoryWithIndex=&IOService::getDeviceMemoryWithIndex;
__attribute__((used,visibility("default"))) auto slot_getDeviceMemory=&IOService::getDeviceMemory;
__attribute__((used,visibility("default"))) auto slot_setDeviceMemory=&IOService::setDeviceMemory;
}
