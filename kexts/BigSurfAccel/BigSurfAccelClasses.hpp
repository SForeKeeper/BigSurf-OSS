// BigSurfAccel classes (PLAN §3), declared over the vendored WTL family headers (vendor/wtl, ff64f83).
//
// One subclass per IOAcceleratorFamily2 base, as in WTL's nvaccel_stubs.h / NMX naming (NVAccel ->
// BigSurfAccel, NVSurface -> BigSurfSurface, ...), plus the AGDC client and, for GPU usage (#1050), the
// statistics object and the DRM user client (an IOAccelSubmitter2, the class Activity Monitor's reader
// requires of an accelerator's children; src/DrmClient.cpp). D3.2 declares only what the
// 25G241 ABI forces: the Tahoe trampolines, every pure slot and the private slots we implement
// (generated/BaseOverrides.hpp from abi/contract-25G241.json). D3.3's members: BigSurfAccelMembers.hpp.
//
// Include paths: vendor/wtl/iofam, vendor/wtl/re, vendor/wtl/agdc, generated, abi.
#pragma once

#include "iofam_types.h"
#include "IOGraphicsAccelerator2.h"
#include "IOAccelLegacyDisplayMachine.h"
#include "IOAccelLegacyDisplayPipe.h"
#include "IOAccelLegacySurface.h"
#include "IOAccelEventMachineFast2.h"
#include "IOAccelTask.h"
#include "IOAccelMemoryMap.h"
#include "IOAccelResource2.h"
#include "IOAccelSysMemory.h"
#include "IOAccelVidMemory.h"
#include "IOAccelGLContext2.h"
#include "IOAccel2DContext2.h"
#include "IOAccelCLContext2.h"
#include "IOAccelVideoContext2.h"
#include "IOAccelSubmitter2.h"
#include "IOAccelStatistics2.h"   // abi/: ours, the vendored headers have none
#include "AppleGraphicsDeviceControl_re.h"
#include "BaseOverrides.hpp"
#include "AccelABI.h"

// Members and own overrides of the kext (D3.3) come from BigSurfAccelMembers.hpp when BIGSURF_ACCEL_KEXT
// is defined; without it (the D3.2 probe) every class holds only what the ABI forces.
#ifdef BIGSURF_ACCEL_KEXT
#include "BigSurfAccelMembers.hpp"
#else
#define BIGSURF_MEMBERS(Class)
#endif

#define BIGSURF_ACCEL_CLASS(Class, Base)                                                          \
    class Class : public Base {                                                                   \
        OSDeclareDefaultStructors(Class)                                                          \
    public:                                                                                       \
        BIGSURF_TAHOE_FWD_##Class                                                                 \
        BIGSURF_PURES_##Class                                                                     \
        BIGSURF_OWN_##Class                                                                       \
        BIGSURF_MEMBERS(Class)                                                                    \
    }

BIGSURF_ACCEL_CLASS(BigSurfAccel, IOGraphicsAccelerator2);
BIGSURF_ACCEL_CLASS(BigSurfDisplayMachine, IOAccelLegacyDisplayMachine);
BIGSURF_ACCEL_CLASS(BigSurfDisplayPipe, IOAccelLegacyDisplayPipe);
BIGSURF_ACCEL_CLASS(BigSurfSurface, IOAccelLegacySurface);
BIGSURF_ACCEL_CLASS(BigSurfEventMachine, IOAccelEventMachineFast2);
BIGSURF_ACCEL_CLASS(BigSurfTask, IOAccelTask);
BIGSURF_ACCEL_CLASS(BigSurfMemoryMap, IOAccelMemoryMap);
BIGSURF_ACCEL_CLASS(BigSurfResource, IOAccelResource2);
BIGSURF_ACCEL_CLASS(BigSurfSysMemory, IOAccelSysMemory);
BIGSURF_ACCEL_CLASS(BigSurfVidMemory, IOAccelVidMemory);
BIGSURF_ACCEL_CLASS(BigSurfGLContext, IOAccelGLContext2);
BIGSURF_ACCEL_CLASS(BigSurf2DContext, IOAccel2DContext2);
BIGSURF_ACCEL_CLASS(BigSurfCLContext, IOAccelCLContext2);
BIGSURF_ACCEL_CLASS(BigSurfVideoContext, IOAccelVideoContext2);
BIGSURF_ACCEL_CLASS(BigSurfAGDC, AppleGraphicsDeviceControl);
BIGSURF_ACCEL_CLASS(BigSurfStatistics, IOAccelStatistics2);
BIGSURF_ACCEL_CLASS(IOAccelBigSurfDRMClient, IOAccelSubmitter2);

// The classes one translation unit defines; D3.3's kext uses the same list.
#define BIGSURF_ACCEL_CLASSES(X)                                                                  \
    X(BigSurfAccel, IOGraphicsAccelerator2) X(BigSurfDisplayMachine, IOAccelLegacyDisplayMachine)  \
    X(BigSurfDisplayPipe, IOAccelLegacyDisplayPipe) X(BigSurfSurface, IOAccelLegacySurface)        \
    X(BigSurfEventMachine, IOAccelEventMachineFast2) X(BigSurfTask, IOAccelTask)                   \
    X(BigSurfMemoryMap, IOAccelMemoryMap) X(BigSurfResource, IOAccelResource2)                     \
    X(BigSurfSysMemory, IOAccelSysMemory) X(BigSurfVidMemory, IOAccelVidMemory)                    \
    X(BigSurfGLContext, IOAccelGLContext2) X(BigSurf2DContext, IOAccel2DContext2)                  \
    X(BigSurfCLContext, IOAccelCLContext2) X(BigSurfVideoContext, IOAccelVideoContext2)            \
    X(BigSurfAGDC, AppleGraphicsDeviceControl) X(BigSurfStatistics, IOAccelStatistics2)           \
    X(IOAccelBigSurfDRMClient, IOAccelSubmitter2)
