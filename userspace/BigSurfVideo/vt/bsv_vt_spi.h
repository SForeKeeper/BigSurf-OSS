// VideoToolbox decoder SPI (#112). Apple ships no header for it; the layouts
// are the published ones (WebKit's CMBaseObjectSPI.h and VTVideoDecoderSPI.h, BSD). The symbols are exported by
// CoreMedia and VideoToolbox and listed in the SDK's .tbd stubs.
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef struct OpaqueCMBaseClass *CMBaseClassID;

// CMBaseClass and BSVDecoderClass use #pragma pack(push, 4) across architectures; CMBaseClassVersion
// (<CoreMedia/CMBase.h>) is uint32_t on x86_64 macOS (offset 4) and uintptr_t on arm64 macOS (offset 8).
#pragma pack(push, 4)
typedef struct {
    CMBaseClassVersion version;
    size_t derivedStorageSize;
    Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
    OSStatus (*invalidate)(CMBaseObjectRef);
    void (*finalize)(CMBaseObjectRef);
    CFStringRef (*copyDebugDescription)(CMBaseObjectRef);
    OSStatus (*copyProperty)(CMBaseObjectRef, CFStringRef key, CFAllocatorRef, void *valueOut);
    OSStatus (*setProperty)(CMBaseObjectRef, CFStringRef key, CFTypeRef value);
    OSStatus (*notificationBarrier)(CMBaseObjectRef);
    const void *protocolTable;
} BSVBaseClass;
#pragma pack(pop)

typedef struct {
    const void *reserved;
    const BSVBaseClass *baseClass;
} BSVBaseVTable;

typedef CMBaseObjectRef BSVDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *BSVDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *BSVDecoderFrame;

#pragma pack(push, 4)
typedef struct {
    CMBaseClassVersion version;
    OSStatus (*startSession)(BSVDecoderRef, BSVDecoderSession, CMVideoFormatDescriptionRef);
    OSStatus (*decodeFrame)(BSVDecoderRef, BSVDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *);
    OSStatus (*copySupportedPropertyDictionary)(BSVDecoderRef, CFDictionaryRef *);
    OSStatus (*setProperties)(BSVDecoderRef, CFDictionaryRef);
    OSStatus (*copySerializableProperties)(BSVDecoderRef, CFAllocatorRef, CFDictionaryRef *);
    Boolean (*canAcceptFormatDescription)(BSVDecoderRef, CMFormatDescriptionRef);
    OSStatus (*finishDelayedFrames)(BSVDecoderRef);
    void *reserved[3];
} BSVDecoderClass;
#pragma pack(pop)

typedef struct {
    BSVBaseVTable base;
    const BSVDecoderClass *decoderClass;
} BSVDecoderVTable;

// The factory VTRegisterVideoDecoderWithInfo takes.
typedef OSStatus (*BSVDecoderFactory)(FourCharCode codec, CFAllocatorRef, BSVDecoderRef *out);

extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const BSVBaseVTable *, CMBaseClassID, CMBaseObjectRef *);
extern void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
extern CMBaseClassID VTVideoDecoderGetClassID(void);
extern OSStatus VTRegisterVideoDecoderWithInfo(FourCharCode codec, CFDictionaryRef info, BSVDecoderFactory factory);
extern CFDictionaryRef VTDecoderSessionGetDestinationPixelBufferAttributes(BSVDecoderSession);
// The decoder's output (V3): it states its buffers' attributes, takes them from the session's pool and hands each
// frame back, once, with its picture, a drop flag or an error.
extern OSStatus VTDecoderSessionSetPixelBufferAttributes(BSVDecoderSession, CFDictionaryRef);
extern CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(BSVDecoderSession);
extern OSStatus VTDecoderSessionEmitDecodedFrame(BSVDecoderSession, BSVDecoderFrame, OSStatus, VTDecodeInfoFlags, CVImageBufferRef);
