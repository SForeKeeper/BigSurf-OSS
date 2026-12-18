// VideoToolbox encoder SPI declarations (#466, #772).
// Published layout reference: mickys/nvenc, 90d1d6a291fac6e7bccd5689b5a04971fe46d214,
// vt/nvencvt.c:40-59,566,857-875,894-903; symbols exported by VideoToolbox.tbd.
// BSVEncoderClass uses #pragma pack(push, 4) with CMBaseClassVersion (uint32_t on x86_64,
// uintptr_t on arm64 per <CoreMedia/CMBase.h>), passes CMVideoDimensions by value, takes
// two CMTime arguments (presentationTimeStamp, duration) in encodeFrame, and carries eight
// reserved slots.
#pragma once
#include "bsv_vt_spi.h"

typedef CMBaseObjectRef BSVEncoderRef;
typedef struct OpaqueVTEncoderSession *BSVEncoderSession;
typedef struct OpaqueVTEncoderFrame *BSVEncoderFrame;

#pragma pack(push, 4)
typedef struct {
    CMBaseClassVersion version;
    OSStatus (*startSession)(BSVEncoderRef, BSVEncoderSession, CMVideoDimensions);
    OSStatus (*encodeFrame)(BSVEncoderRef, BSVEncoderFrame, CVImageBufferRef, CMTime, CMTime,
                           CFDictionaryRef, VTEncodeInfoFlags *);
    OSStatus (*completeFrames)(BSVEncoderRef, CMTime);
    OSStatus (*copySupportedPropertyDictionary)(BSVEncoderRef, CFDictionaryRef *);
    void *reserved[8];
} BSVEncoderClass;
#pragma pack(pop)

typedef struct {
    BSVBaseVTable base;
    const BSVEncoderClass *encoderClass;
} BSVEncoderVTable;

typedef OSStatus (*BSVEncoderFactory)(FourCharCode, CFAllocatorRef, BSVEncoderRef *);

extern CMBaseClassID VTVideoEncoderGetClassID(void);
extern OSStatus VTRegisterVideoEncoderWithInfo(FourCharCode, CFDictionaryRef, BSVEncoderFactory);
extern OSStatus VTEncoderSessionSetPixelBufferAttributes(BSVEncoderSession, CFDictionaryRef);
extern OSStatus VTEncoderSessionEmitEncodedFrame(BSVEncoderSession, BSVEncoderFrame, OSStatus,
                                                 VTEncodeInfoFlags, CMSampleBufferRef);
