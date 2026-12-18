/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#pragma once
#include <libkern/c++/OSObject.h>
#include <IOKit/IOService.h>
#include <IOKit/graphics/IOAccelTypes.h>  /* BigSurf: IOAccelBounds, IOAccelSurfaceInformation, IOAccelSurfaceScaling */
/* BigSurf: enums, not typedefs. 25G241 mangles these parameters by name (Tahoe "retyped" them from unsigned
   int), so with real enum types the 7 retyped slots bind to Apple's exported symbols and need no trampoline. */
enum IOAccelStereoMode : unsigned int {};
enum eDoSwap : unsigned int {};
enum eIOAccelSurfaceShapeBits : unsigned int {};
enum eLockType : unsigned int {};
class IORangeAllocator;   /* BigSurf: used by IOAccelTask::init */
class IOAccelDrawable2;   /* BigSurf: IOAccelGLContext2 pure slots (25G241 names) */
class IOAccel2DBlitRectStruc;
class IOAccelAllocationInfo;
/* BigSurf: IOAccelBounds is a typedef'd struct in IOAccelTypes.h */
class IOAccelChannel2;
class IOAccelClientSharedRO;
class IOAccelClientSharedRW;
class IOAccelCommandDescriptor;
class IOAccelCommandStreamInfo;
class IOAccelContextConfig;
class IOAccelContextGetDataBufferIn;
class IOAccelContextGetDataBufferOut;
class IOAccelDeviceRegion;
class IOAccelDisplayPipeScaler;
class IOAccelDisplayPipeTransaction2;
class IOAccelEvent;
class IOAccelEventFence;
class IOAccelEventQueue;
class IOAccelGetResourceInfoReturnData;
class IOAccelNewResourceArgs;
class IOAccelResourcePrivate;
class IOAccelSidebandBufferHeader;
/* BigSurf: IOAccelSurfaceInformation is in IOAccelTypes.h */
/* BigSurf: IOAccelSurfaceScaling is in IOAccelTypes.h */
class _AMDSurfaceSwapSyncOptions;
class vendevtBarrierRec;
class vendevtCommandRec;
class IOAccel2DContext2;
class IOAccelCLContext2;
class IOAccelContext2;
class IOAccelDisplayMachine;
class IOAccelDisplayPipe;
class IOAccelEventMachine2;
class IOAccelEventMachineFast2;
class IOAccelGLContext2;
class IOAccelLegacyDisplayMachine;
class IOAccelLegacyDisplayPipe;
class IOAccelLegacySurface;
class IOAccelMemory;
class IOAccelMemoryMap;
class IOAccelResource2;
class IOAccelShared2;
class IOAccelSubmitter2;
class IOAccelSurface;
class IOAccelSysMemory;
class IOAccelTask;
class IOAccelVidMemory;
class IOAccelVideoContext2;
