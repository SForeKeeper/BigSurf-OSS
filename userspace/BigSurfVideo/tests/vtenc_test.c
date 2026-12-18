// Real x86_64/Rosetta VTCompressionSession + VTDecompressionSession tests for
// libbsvenc_vt.dylib (#466, #771, #772).
//
// Modes (each runs in a fresh process because VideoToolbox encoder registration is
// process-lifetime):
//   --diagnostic LIB                     #771 ABI/property/refusal checks with no backend
//   --backend sw LIB                     libavcodec software encode + VT decode round trip
//   --backend va --va-lib MOCK --drm-device NODE LIB
//                                        libva hardware backend over bsv_mock_va double
//   --backend va-missing LIB             libva backend refusal when no DRM node exists
#include "../vt/bsv_enc_vt.h"
#include "../vt/bsv_enc_vt_spi.h"
#include "bsv_mock_va.h"

#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <va/va.h>

extern const BSVBaseVTable *CMBaseObjectGetVTable(CMBaseObjectRef);

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); } } while (0)
#define REQUIRE(x) do { ++checks; if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static const bsv_encvt_api *api;

static void test_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void test_log(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    fputc('\n', stderr);
    va_end(a);
}

static CFNumberRef num_f64(double n)
{
    return CFNumberCreate(NULL, kCFNumberDoubleType, &n);
}

static CFNumberRef num_i32(int n)
{
    return CFNumberCreate(NULL, kCFNumberIntType, &n);
}

static bool is_bigsurf_id(CFStringRef id)
{
    if (!id) return false;
    return CFStringHasPrefix(id, CFSTR("org.bigsurf.videoencoder."));
}

static unsigned count_listed(CFStringRef h264_id, CFStringRef hevc_id, CFBooleanRef want_hw)
{
    CFArrayRef list = NULL;
    REQUIRE(VTCopyVideoEncoderList(NULL, &list) == noErr && list);
    unsigned n = 0;
    for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
        CFDictionaryRef item = CFArrayGetValueAtIndex(list, i);
        CFStringRef id = CFDictionaryGetValue(item, kVTVideoEncoderList_EncoderID);
        if (!is_bigsurf_id(id)) continue;
        if (h264_id && hevc_id && !CFEqual(id, h264_id) && !CFEqual(id, hevc_id)) continue;
        if (want_hw) {
            CFTypeRef hw = CFDictionaryGetValue(item, kVTVideoEncoderList_IsHardwareAccelerated);
            if (want_hw == kCFBooleanTrue) CHECK(hw == kCFBooleanTrue);
            else CHECK(!hw || hw == kCFBooleanFalse);
        }
        CFNumberRef codec = CFDictionaryGetValue(item, kVTVideoEncoderList_CodecType);
        int32_t cc = 0;
        REQUIRE(codec && CFNumberGetValue(codec, kCFNumberSInt32Type, &cc));
        if (h264_id && CFEqual(id, h264_id)) CHECK(cc == kCMVideoCodecType_H264);
        if (hevc_id && CFEqual(id, hevc_id)) CHECK(cc == kCMVideoCodecType_HEVC);
        ++n;
    }
    CFRelease(list);
    return n;
}

static void set_and_verify_number(VTCompressionSessionRef session, CFStringRef key, double n)
{
    CFNumberRef value = num_f64(n);
    CHECK(VTSessionSetProperty(session, key, value) == noErr);
    CFRelease(value);
    CFTypeRef got = NULL;
    CHECK(VTSessionCopyProperty(session, key, NULL, &got) == noErr);
    double actual = 0;
    CHECK(got && CFGetTypeID(got) == CFNumberGetTypeID() &&
          CFNumberGetValue(got, kCFNumberDoubleType, &actual) && fabs(actual - n) < 1e-6);
    if (got) CFRelease(got);
}

// ---- Deterministic test patterns & PSNR -----------------------------------------------------------------------------

static uint32_t hash32(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}

static uint8_t pattern_luma(int x, int y, unsigned frame_idx, bool noisy)
{
    int gx = (x + (int)frame_idx * 5) & 255;
    int gy = (y + (int)frame_idx * 3) & 255;
    int base = 36 + ((gx * 3 + gy * 2) % 160);
    if (((x / 24 + y / 24 + (int)frame_idx) & 3) == 0) base = 200;
    if (noisy) {
        uint32_t h = hash32((uint32_t)x * 73856093u ^ (uint32_t)y * 19349663u ^ frame_idx * 83492791u);
        base = 32 + (int)(h % 184u);
    }
    return (uint8_t)base;
}

static CVPixelBufferRef make_nv12_frame(CVPixelBufferPoolRef pool, int w, int h, unsigned idx, bool noisy)
{
    CVPixelBufferRef pb = NULL;
    if (pool) {
        REQUIRE(CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) == kCVReturnSuccess && pb);
    } else {
        CFDictionaryRef ios = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *k[] = { kCVPixelBufferIOSurfacePropertiesKey };
        const void *v[] = { ios };
        CFDictionaryRef attrs = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        REQUIRE(CVPixelBufferCreate(NULL, (size_t)w, (size_t)h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, attrs, &pb) == kCVReturnSuccess && pb);
        CFRelease(attrs);
        CFRelease(ios);
    }
    REQUIRE(CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess);
    uint8_t *y_plane = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    uint8_t *uv_plane = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t sy = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    size_t suv = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            y_plane[(size_t)y * sy + (size_t)x] = pattern_luma(x, y, idx, noisy);
    for (int y = 0; y < h / 2; ++y) {
        for (int x = 0; x < w / 2; ++x) {
            uv_plane[(size_t)y * suv + (size_t)(2 * x + 0)] = (uint8_t)(96 + ((x * 2 + (int)idx * 3) & 63));
            uv_plane[(size_t)y * suv + (size_t)(2 * x + 1)] = (uint8_t)(160 - ((y * 2 + (int)idx * 2) & 63));
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

static CVPixelBufferRef make_bgra_frame(int w, int h, unsigned idx)
{
    CFDictionaryRef ios = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *k[] = { kCVPixelBufferIOSurfacePropertiesKey };
    const void *v[] = { ios };
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferRef pb = NULL;
    REQUIRE(CVPixelBufferCreate(NULL, (size_t)w, (size_t)h, kCVPixelFormatType_32BGRA, attrs, &pb) == kCVReturnSuccess && pb);
    CFRelease(attrs);
    CFRelease(ios);

    REQUIRE(CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess);
    uint8_t *base = CVPixelBufferGetBaseAddress(pb);
    size_t stride = CVPixelBufferGetBytesPerRow(pb);
    for (int y = 0; y < h; ++y) {
        uint8_t *row = base + (size_t)y * stride;
        for (int x = 0; x < w; ++x) {
            uint8_t g = (uint8_t)(40 + ((x * 2 + y + (int)idx * 6) % 180));
            row[4 * x + 0] = g;
            row[4 * x + 1] = g;
            row[4 * x + 2] = g;
            row[4 * x + 3] = 255;
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

// Wraps an explicit 256-byte row-padded 32BGRA IOSurface via CVPixelBufferCreateWithIOSurface,
// matching SCStream / CGDisplayStream frame delivery in parsecd (#773, #932).
static CVPixelBufferRef make_iosurface_bgra_frame(int w, int h, unsigned idx, IOSurfaceRef *out_surface)
{
    int32_t stride = (w * 4 + 255) & ~255;
    int32_t bpe = 4, alloc_sz = stride * h;
    int32_t pf = kCVPixelFormatType_32BGRA;
    CFNumberRef nw = num_i32(w), nh = num_i32(h), nbpe = num_i32(bpe);
    CFNumberRef nbpr = num_i32(stride), nsz = num_i32(alloc_sz), npf = num_i32(pf);
    const void *sk[] = {
        kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
        kIOSurfaceBytesPerRow, kIOSurfaceAllocSize, kIOSurfacePixelFormat,
    };
    const void *sv[] = { nw, nh, nbpe, nbpr, nsz, npf };
    CFDictionaryRef props = CFDictionaryCreate(NULL, sk, sv, 6, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    IOSurfaceRef surf = IOSurfaceCreate(props);
    CFRelease(props);
    CFRelease(nw); CFRelease(nh); CFRelease(nbpe); CFRelease(nbpr); CFRelease(nsz); CFRelease(npf);
    REQUIRE(surf != NULL);

    REQUIRE(IOSurfaceLock(surf, 0, NULL) == kIOReturnSuccess);
    uint8_t *base = IOSurfaceGetBaseAddress(surf);
    size_t row_bytes = IOSurfaceGetBytesPerRow(surf);
    REQUIRE(base && row_bytes >= (size_t)(w * 4));
    for (int y = 0; y < h; ++y) {
        uint8_t *row = base + (size_t)y * row_bytes;
        for (int x = 0; x < w; ++x) {
            uint8_t v = pattern_luma(x, y, idx, false);
            row[4 * x + 0] = v;
            row[4 * x + 1] = v;
            row[4 * x + 2] = v;
            row[4 * x + 3] = 255;
        }
    }
    REQUIRE(IOSurfaceUnlock(surf, 0, NULL) == kIOReturnSuccess);

    IOSurfaceIncrementUseCount(surf);
    CVPixelBufferRef pb = NULL;
    REQUIRE(CVPixelBufferCreateWithIOSurface(NULL, surf, NULL, &pb) == kCVReturnSuccess && pb);
    IOSurfaceDecrementUseCount(surf);
    CHECK(CVPixelBufferGetIOSurface(pb) == surf);
    size_t ext_l = 0, ext_r = 0, ext_t = 0, ext_b = 0;
    CVPixelBufferGetExtendedPixels(pb, &ext_l, &ext_r, &ext_t, &ext_b);
    CHECK(CVPixelBufferGetWidth(pb) == (size_t)w && CVPixelBufferGetHeight(pb) == (size_t)h);
    if (out_surface) *out_surface = surf;
    else CFRelease(surf);
    return pb;
}

// Wraps an explicit bi-planar 420v IOSurface via CVPixelBufferCreateWithIOSurface (#773).
static CVPixelBufferRef make_iosurface_nv12_frame(int w, int h, unsigned idx, IOSurfaceRef *out_surface)
{
    int32_t y_bpr = (w + 63) & ~63;
    int32_t uv_w = w / 2, uv_h = h / 2;
    int32_t uv_bpr = (uv_w * 2 + 63) & ~63;
    int32_t y_size = y_bpr * h;
    int32_t uv_off = (y_size + 63) & ~63;
    int32_t uv_size = uv_bpr * uv_h;
    int32_t total = uv_off + uv_size;
    int32_t pf = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;

    CFNumberRef p0_w = num_i32(w), p0_h = num_i32(h), p0_bpe = num_i32(1), p0_bpr = num_i32(y_bpr), p0_off = num_i32(0), p0_sz = num_i32(y_size);
    const void *p0k[] = {
        kIOSurfacePlaneWidth, kIOSurfacePlaneHeight, kIOSurfacePlaneBytesPerElement,
        kIOSurfacePlaneBytesPerRow, kIOSurfacePlaneOffset, kIOSurfacePlaneSize,
    };
    const void *p0v[] = { p0_w, p0_h, p0_bpe, p0_bpr, p0_off, p0_sz };
    CFDictionaryRef plane0 = CFDictionaryCreate(NULL, p0k, p0v, 6, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(p0_w); CFRelease(p0_h); CFRelease(p0_bpe); CFRelease(p0_bpr); CFRelease(p0_off); CFRelease(p0_sz);

    CFNumberRef p1_w = num_i32(uv_w), p1_h = num_i32(uv_h), p1_bpe = num_i32(2), p1_bpr = num_i32(uv_bpr), p1_off = num_i32(uv_off), p1_sz = num_i32(uv_size);
    const void *p1v[] = { p1_w, p1_h, p1_bpe, p1_bpr, p1_off, p1_sz };
    CFDictionaryRef plane1 = CFDictionaryCreate(NULL, p0k, p1v, 6, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(p1_w); CFRelease(p1_h); CFRelease(p1_bpe); CFRelease(p1_bpr); CFRelease(p1_off); CFRelease(p1_sz);

    const void *planes_v[] = { plane0, plane1 };
    CFArrayRef planes = CFArrayCreate(NULL, planes_v, 2, &kCFTypeArrayCallBacks);
    CFRelease(plane0); CFRelease(plane1);

    CFNumberRef nw = num_i32(w), nh = num_i32(h), npf = num_i32(pf), nsz = num_i32(total);
    const void *sk[] = { kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfacePixelFormat, kIOSurfaceAllocSize, kIOSurfacePlaneInfo };
    const void *sv[] = { nw, nh, npf, nsz, planes };
    CFDictionaryRef props = CFDictionaryCreate(NULL, sk, sv, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    IOSurfaceRef surf = IOSurfaceCreate(props);
    CFRelease(props); CFRelease(planes); CFRelease(nw); CFRelease(nh); CFRelease(npf); CFRelease(nsz);
    REQUIRE(surf != NULL);

    CVPixelBufferRef pb = NULL;
    REQUIRE(CVPixelBufferCreateWithIOSurface(NULL, surf, NULL, &pb) == kCVReturnSuccess && pb);
    CHECK(CVPixelBufferGetIOSurface(pb) == surf);
    CHECK(CVPixelBufferGetWidthOfPlane(pb, 0) == (size_t)w && CVPixelBufferGetHeightOfPlane(pb, 0) == (size_t)h);
    CHECK(CVPixelBufferGetWidthOfPlane(pb, 1) == (size_t)uv_w && CVPixelBufferGetHeightOfPlane(pb, 1) == (size_t)uv_h);

    REQUIRE(CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess);
    uint8_t *yp = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    uint8_t *uvp = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t sy = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    size_t suv = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            yp[(size_t)y * sy + (size_t)x] = pattern_luma(x, y, idx, false);
    for (int y = 0; y < uv_h; ++y) {
        for (int x = 0; x < uv_w; ++x) {
            uvp[(size_t)y * suv + (size_t)(2 * x + 0)] = (uint8_t)(96 + ((x * 2 + (int)idx * 3) & 63));
            uvp[(size_t)y * suv + (size_t)(2 * x + 1)] = (uint8_t)(160 - ((y * 2 + (int)idx * 2) & 63));
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);

    if (out_surface) *out_surface = surf;
    else CFRelease(surf);
    return pb;
}

static double compute_luma_psnr(CVPixelBufferRef a, CVPixelBufferRef b)
{
    int w = (int)CVPixelBufferGetWidth(a), h = (int)CVPixelBufferGetHeight(a);
    REQUIRE((int)CVPixelBufferGetWidth(b) == w && (int)CVPixelBufferGetHeight(b) == h);
    REQUIRE(CVPixelBufferLockBaseAddress(a, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
    REQUIRE(CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
    const uint8_t *ya = CVPixelBufferGetBaseAddressOfPlane(a, 0);
    const uint8_t *yb = CVPixelBufferGetBaseAddressOfPlane(b, 0);
    size_t sa = CVPixelBufferGetBytesPerRowOfPlane(a, 0);
    size_t sb = CVPixelBufferGetBytesPerRowOfPlane(b, 0);
    double sse = 0.0;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            double d = (double)ya[(size_t)y * sa + (size_t)x] - (double)yb[(size_t)y * sb + (size_t)x];
            sse += d * d;
        }
    }
    CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferUnlockBaseAddress(a, kCVPixelBufferLock_ReadOnly);
    double mse = sse / ((double)w * (double)h);
    if (mse <= 1e-9) return 99.0;
    return 10.0 * log10((255.0 * 255.0) / mse);
}

// ---- Direct SPI & #771 diagnostic mode ------------------------------------------------------------------------------

static _Atomic unsigned diag_samples, diag_unavailable, diag_unexpected;

static void diag_output(void *opaque, void *frame, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample)
{
    (void)opaque; (void)frame; (void)flags;
    if (sample) atomic_fetch_add(&diag_samples, 1);
    if (!sample && status == kVTVideoEncoderNotAvailableNowErr) atomic_fetch_add(&diag_unavailable, 1);
    else atomic_fetch_add(&diag_unexpected, 1);
}

static void direct_factory_checks(void *lib, bool expect_backend_true)
{
    BSVEncoderFactory factory = (BSVEncoderFactory)dlsym(lib, "BSVEncVT_CreateInstance");
    REQUIRE(factory);
    CHECK(factory(kCMVideoCodecType_H264, NULL, NULL) == kVTParameterErr);
    BSVEncoderRef object = (BSVEncoderRef)(uintptr_t)1;
    CHECK(factory(kCMVideoCodecType_AV1, NULL, &object) == kVTCouldNotFindVideoEncoderErr && !object);

    bsv_encvt_counts before, after;
    api->counts(&before);
    REQUIRE(factory(kCMVideoCodecType_H264, NULL, &object) == noErr && object);
    const BSVEncoderVTable *vt = (const BSVEncoderVTable *)CMBaseObjectGetVTable(object);
    REQUIRE(vt && vt->encoderClass && vt->base.baseClass);
    const BSVEncoderClass *enc = vt->encoderClass;
    const BSVBaseClass *base = vt->base.baseClass;
    CHECK(enc->version == 1 && base->version == 1);
    CHECK(enc->startSession(object, NULL, (CMVideoDimensions){ 64, 48 }) == kVTParameterErr);
    CHECK(enc->completeFrames(object, kCMTimeIndefinite) == kVTInvalidSessionErr);
    CHECK(enc->copySupportedPropertyDictionary(object, NULL) == kVTParameterErr);

    CFTypeRef value = NULL;
    CHECK(base->copyProperty(object, CFSTR("Unknown"), NULL, &value) == kVTPropertyNotSupportedErr && !value);
    CHECK(base->copyProperty(object, CFSTR(BSV_ENCVT_BACKEND_KEY), NULL, NULL) == kVTParameterErr);
    CHECK(base->copyProperty(object, CFSTR(BSV_ENCVT_BACKEND_KEY), NULL, &value) == noErr &&
          value == (expect_backend_true ? kCFBooleanTrue : kCFBooleanFalse));
    if (value) { CFRelease(value); value = NULL; }
    CHECK(base->setProperty(object, NULL, kCFBooleanTrue) == kVTParameterErr);
    CHECK(base->setProperty(object, kVTCompressionPropertyKey_RealTime, NULL) == kVTParameterErr);
    CHECK(base->setProperty(object, kVTCompressionPropertyKey_AverageBitRate, kCFBooleanTrue) != noErr);
    CHECK(base->setProperty(object, kVTVideoEncoderSpecification_EnableLowLatencyRateControl, kCFBooleanTrue) == noErr);
    CHECK(base->copyProperty(object, kVTVideoEncoderSpecification_EnableLowLatencyRateControl, NULL, &value) == noErr &&
          value == kCFBooleanTrue);
    if (value) { CFRelease(value); value = NULL; }
    const void *ptk[] = { kVTPixelTransferPropertyKey_RealTime };
    const void *ptv[] = { kCFBooleanTrue };
    CFDictionaryRef ptd = CFDictionaryCreate(NULL, ptk, ptv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CHECK(base->setProperty(object, kVTCompressionPropertyKey_PixelTransferProperties, ptd) == noErr);
    CFRelease(ptd);
    CHECK(base->copyProperty(object, kVTCompressionPropertyKey_PixelTransferProperties, NULL, &value) == noErr &&
          value && CFGetTypeID(value) == CFDictionaryGetTypeID() &&
          CFDictionaryGetValue(value, kVTPixelTransferPropertyKey_RealTime) == kCFBooleanTrue);
    if (value) { CFRelease(value); value = NULL; }
    CFDictionaryRef sup = NULL;
    CHECK(enc->copySupportedPropertyDictionary(object, &sup) == noErr && sup &&
          CFDictionaryContainsKey(sup, kVTCompressionPropertyKey_AllowOpenGOP) &&
          CFDictionaryContainsKey(sup, kVTCompressionPropertyKey_MaxAllowedFrameQP) &&
          CFDictionaryContainsKey(sup, CFSTR("MaximumRealTimeFrameRate")) &&
          CFDictionaryContainsKey(sup, kVTCompressionPropertyKey_PixelTransferProperties));
    if (sup) CFRelease(sup);

    CFStringRef debug = base->copyDebugDescription(object);
    CHECK(debug && CFGetTypeID(debug) == CFStringGetTypeID());
    if (debug) CFRelease(debug);

    CHECK(base->invalidate(object) == noErr);
    CHECK(base->invalidate(object) == noErr);
    CHECK(base->copyProperty(object, CFSTR(BSV_ENCVT_BACKEND_KEY), NULL, &value) == kVTInvalidSessionErr && !value);
    CHECK(base->setProperty(object, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) == kVTInvalidSessionErr);
    CHECK(enc->completeFrames(object, kCMTimeIndefinite) == kVTInvalidSessionErr);
    CFDictionaryRef properties = NULL;
    CHECK(enc->copySupportedPropertyDictionary(object, &properties) == kVTInvalidSessionErr && !properties);
    CFRelease(object);

    api->counts(&after);
    CHECK(after.created == before.created + 1 &&
          after.invalidated == before.invalidated + 1 &&
          after.finalized == before.finalized + 1);
}

static void check_diagnostic_session(FourCharCode codec, CFStringRef id)
{
    const void *keys[] = { kVTVideoEncoderSpecification_EncoderID };
    const void *values[] = { id };
    CFDictionaryRef spec = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    bsv_encvt_counts before, after;
    api->counts(&before);
    VTCompressionSessionRef session = NULL;
    OSStatus status = VTCompressionSessionCreate(NULL, 64, 48, codec, spec, NULL, NULL, diag_output, NULL, &session);
    REQUIRE(status == noErr && session);
    CFRelease(spec);
    api->counts(&after);
    CHECK(after.created == before.created + 1 && after.started == before.started + 1);

    CFTypeRef got = NULL;
    CHECK(VTSessionCopyProperty(session, CFSTR(BSV_ENCVT_BACKEND_KEY), NULL, &got) == noErr && got == kCFBooleanFalse);
    if (got) CFRelease(got);
    got = NULL;
    CHECK(VTSessionCopyProperty(session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &got) == noErr && got == kCFBooleanFalse);
    if (got) CFRelease(got);

    CHECK(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) == noErr);
    CHECK(VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse) == noErr);
    CHECK(VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanTrue) != noErr);
    set_and_verify_number(session, kVTCompressionPropertyKey_AverageBitRate, 8000000);
    set_and_verify_number(session, kVTCompressionPropertyKey_ExpectedFrameRate, 59.94);
    set_and_verify_number(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, 120);

    const double bad[] = { 0, -1, NAN, INFINITY, 1.5 };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        CFNumberRef value = num_f64(bad[i]);
        CHECK(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, value) != noErr);
        CFRelease(value);
    }
    CHECK(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, CFSTR("true")) != noErr);
    CHECK(VTSessionSetProperty(session, CFSTR("BigSurfUnknownProperty"), kCFBooleanTrue) != noErr);
    CHECK(VTSessionSetProperty(session, CFSTR(BSV_ENCVT_BACKEND_KEY), kCFBooleanTrue) != noErr);
    CHECK(VTCompressionSessionPrepareToEncodeFrames(session) == noErr);
    CHECK(VTCompressionSessionCompleteFrames(session, kCMTimeIndefinite) == noErr);

    unsigned errors_before = atomic_load(&diag_unavailable);
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session);
    REQUIRE(pool);
    CVPixelBufferRef pixel = NULL;
    REQUIRE(CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pixel) == kCVReturnSuccess && pixel);
    const void *forcekeys[] = { kVTEncodeFrameOptionKey_ForceKeyFrame };
    const void *forcevals[] = { kCFBooleanTrue };
    CFDictionaryRef frame = CFDictionaryCreate(NULL, forcekeys, forcevals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    VTEncodeInfoFlags flags = 0;
    status = VTCompressionSessionEncodeFrame(session, pixel, CMTimeMake(0, 60), CMTimeMake(1, 60), frame, NULL, &flags);
    CHECK(status == noErr || status == kVTVideoEncoderNotAvailableNowErr);
    CHECK(VTCompressionSessionCompleteFrames(session, kCMTimeIndefinite) == noErr);
    CHECK(atomic_load(&diag_unavailable) == errors_before + (status == noErr ? 1u : 0u));
    CHECK(atomic_load(&diag_unexpected) == 0);
    CFRelease(frame);
    CVPixelBufferRelease(pixel);

    VTCompressionSessionInvalidate(session);
    VTCompressionSessionInvalidate(session);
    CHECK(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) != noErr);
    CFRelease(session);

    api->counts(&after);
    CHECK(after.encode_refused == before.encode_refused + 1);
    CHECK(after.invalidated == before.invalidated + 1 && after.finalized == before.finalized + 1);
    CHECK(atomic_load(&diag_samples) == 0);
}

static int run_diagnostic_suite(void *lib)
{
    CHECK(api->backend_available);
    CHECK(count_listed(NULL, NULL, NULL) == 0);
    direct_factory_checks(lib, false);
    CHECK(api->register_diagnostic() == noErr);
    CHECK(count_listed(CFSTR(BSV_ENCVT_DIAG_H264_ID), CFSTR(BSV_ENCVT_DIAG_HEVC_ID), kCFBooleanFalse) == 2);
    CHECK(api->register_diagnostic() == noErr);
    CHECK(count_listed(CFSTR(BSV_ENCVT_DIAG_H264_ID), CFSTR(BSV_ENCVT_DIAG_HEVC_ID), kCFBooleanFalse) == 2);

    check_diagnostic_session(kCMVideoCodecType_H264, CFSTR(BSV_ENCVT_DIAG_H264_ID));
    check_diagnostic_session(kCMVideoCodecType_HEVC, CFSTR(BSV_ENCVT_DIAG_HEVC_ID));

    bsv_encvt_counts c;
    api->counts(&c);
    printf("diagnostic: output-samples=%u backend-refusals=%llu error-callbacks=%u live-objects=%llu\n",
           atomic_load(&diag_samples), (unsigned long long)c.encode_refused,
           atomic_load(&diag_unavailable), (unsigned long long)(c.created - c.finalized));
    CHECK(c.created == c.finalized && c.created == c.invalidated);
    CHECK(c.started == 2 && c.encode_refused == 2 && atomic_load(&diag_unexpected) == 0);
    printf("vtenc_test: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}

// ---- Sample recording & real VTDecompressionSession verification ----------------------------------------------------

enum { MAX_CAPTURED = 128 };

typedef struct {
    VTCompressionSessionRef session;
    bool hevc;
    bool query_prop_in_callback;
    unsigned count;
    unsigned errors;
    OSStatus last_error;
    CMSampleBufferRef samples[MAX_CAPTURED];
    uintptr_t refcons[MAX_CAPTURED];
    bool is_sync[MAX_CAPTURED];
    bool is_depended_on[MAX_CAPTURED];
    size_t byte_sizes[MAX_CAPTURED];
    CMTime pts[MAX_CAPTURED];
    CMTime dts[MAX_CAPTURED];
} sample_sink;

static void verify_sample_structure(CMSampleBufferRef sb, bool hevc, bool *out_sync, bool *out_depended, size_t *out_bytes)
{
    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sb);
    REQUIRE(fmt);
    CHECK(CMFormatDescriptionGetMediaSubType(fmt) == (hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264));

    int nal_len_size = 0;
    size_t ps_count = 0, ps_size = 0;
    const uint8_t *ps_ptr = NULL;
    OSStatus pst = hevc
        ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, &ps_ptr, &ps_size, &ps_count, &nal_len_size)
        : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, &ps_ptr, &ps_size, &ps_count, &nal_len_size);
    CHECK(pst == noErr && ps_ptr && ps_size > 0 && nal_len_size == 4);
    CHECK(ps_count >= (hevc ? 3u : 2u));

    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    CFDictionaryRef att = (atts && CFArrayGetCount(atts) > 0) ? CFArrayGetValueAtIndex(atts, 0) : NULL;
    bool not_sync = att && CFDictionaryGetValue(att, kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue;
    bool depended = !att || CFDictionaryGetValue(att, kCMSampleAttachmentKey_IsDependedOnByOthers) != kCFBooleanFalse;
    *out_sync = !not_sync;
    *out_depended = depended;

    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sb);
    REQUIRE(block);
    size_t total = CMBlockBufferGetDataLength(block);
    CHECK(total > 4);
    *out_bytes = total;
    uint8_t *buf = malloc(total);
    REQUIRE(buf && CMBlockBufferCopyDataBytes(block, 0, total, buf) == kCMBlockBufferNoErr);

    bool saw_vcl = false, saw_idr = false;
    size_t off = 0;
    while (off < total) {
        REQUIRE(total - off > 4);
        uint32_t len = ((uint32_t)buf[off] << 24) | ((uint32_t)buf[off + 1] << 16) |
                       ((uint32_t)buf[off + 2] << 8) | (uint32_t)buf[off + 3];
        off += 4;
        REQUIRE(len > 0 && len <= total - off);
        const uint8_t *nal = buf + off;
        if (!hevc) {
            unsigned t = nal[0] & 0x1fu;
            // avc1 samples must not carry in-band SPS(7), PPS(8), or AUD(9).
            CHECK(t != 7 && t != 8 && t != 9);
            if (t >= 1 && t <= 5) saw_vcl = true;
            if (t == 5) saw_idr = true;
        } else {
            REQUIRE(len >= 2);
            unsigned t = (nal[0] >> 1) & 0x3fu;
            // hvc1 samples must not carry in-band VPS(32), SPS(33), PPS(34), or AUD(35).
            CHECK(t != 32 && t != 33 && t != 34 && t != 35);
            if (t < 32) saw_vcl = true;
            if (t == 19 || t == 20 || t == 21) saw_idr = true;
        }
        off += len;
    }
    CHECK(off == total && saw_vcl);
    CHECK(saw_idr == *out_sync);
    free(buf);
}

static void sink_callback(void *opaque, void *frame_refcon, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample)
{
    (void)flags;
    sample_sink *s = opaque;
    if (s->query_prop_in_callback && s->session) {
        // Re-entrancy check: querying a property inside VTCompressionOutputCallback must
        // never deadlock on the encoder's internal session mutex.
        CFTypeRef rt = NULL;
        CHECK(VTSessionCopyProperty(s->session, kVTCompressionPropertyKey_RealTime, NULL, &rt) == noErr && rt != NULL);
        if (rt) CFRelease(rt);
    }
    if (status != noErr || !sample) {
        ++s->errors;
        s->last_error = status;
        return;
    }
    REQUIRE(s->count < MAX_CAPTURED);
    unsigned idx = s->count++;
    CFRetain(sample);
    s->samples[idx] = sample;
    s->refcons[idx] = (uintptr_t)frame_refcon;
    s->pts[idx] = CMSampleBufferGetPresentationTimeStamp(sample);
    s->dts[idx] = CMSampleBufferGetDecodeTimeStamp(sample);
    verify_sample_structure(sample, s->hevc, &s->is_sync[idx], &s->is_depended_on[idx], &s->byte_sizes[idx]);
}

static void sink_clear(sample_sink *s)
{
    for (unsigned i = 0; i < s->count; ++i)
        if (s->samples[i]) CFRelease(s->samples[i]);
    memset(s, 0, sizeof *s);
}

typedef struct {
    unsigned count;
    unsigned errors;
    CVPixelBufferRef frames[MAX_CAPTURED];
    CMTime pts[MAX_CAPTURED];
} decode_sink;

static void dec_callback(void *opaque, void *source_ref, OSStatus status, VTDecodeInfoFlags flags,
                         CVImageBufferRef image, CMTime pts, CMTime duration)
{
    (void)source_ref; (void)flags; (void)duration;
    decode_sink *d = opaque;
    if (status != noErr || !image) {
        ++d->errors;
        return;
    }
    REQUIRE(d->count < MAX_CAPTURED);
    unsigned idx = d->count++;
    d->frames[idx] = CVPixelBufferRetain(image);
    d->pts[idx] = pts;
}

static void decode_sink_clear(decode_sink *d)
{
    for (unsigned i = 0; i < d->count; ++i)
        if (d->frames[i]) CVPixelBufferRelease(d->frames[i]);
    memset(d, 0, sizeof *d);
}

// Feeds all emitted CMSampleBuffers through a real macOS VTDecompressionSession, recreating
// the decompression session cleanly when the format description changes across a dynamic reconfig.
static void decode_all_samples(const sample_sink *enc_sink, decode_sink *dec_out)
{
    memset(dec_out, 0, sizeof *dec_out);
    REQUIRE(enc_sink->count > 0);
    VTDecompressionSessionRef dec = NULL;
    CMFormatDescriptionRef cur_fmt = NULL;

    int32_t nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef pf = CFNumberCreate(NULL, kCFNumberSInt32Type, &nv12);
    const void *dk[] = { kCVPixelBufferPixelFormatTypeKey };
    const void *dv[] = { pf };
    CFDictionaryRef dest_attrs = CFDictionaryCreate(NULL, dk, dv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(pf);

    VTDecompressionOutputCallbackRecord cb = { .decompressionOutputCallback = dec_callback, .decompressionOutputRefCon = dec_out };
    for (unsigned i = 0; i < enc_sink->count; ++i) {
        CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(enc_sink->samples[i]);
        if (!dec || !VTDecompressionSessionCanAcceptFormatDescription(dec, fmt)) {
            if (dec) {
                CHECK(VTDecompressionSessionFinishDelayedFrames(dec) == noErr);
                CHECK(VTDecompressionSessionWaitForAsynchronousFrames(dec) == noErr);
                VTDecompressionSessionInvalidate(dec);
                CFRelease(dec);
                dec = NULL;
            }
            cur_fmt = fmt;
            REQUIRE(VTDecompressionSessionCreate(NULL, cur_fmt, NULL, dest_attrs, &cb, &dec) == noErr && dec);
        }
        VTDecodeInfoFlags info = 0;
        CHECK(VTDecompressionSessionDecodeFrame(dec, enc_sink->samples[i], kVTDecodeFrame_EnableTemporalProcessing, NULL, &info) == noErr);
    }
    if (dec) {
        CHECK(VTDecompressionSessionFinishDelayedFrames(dec) == noErr);
        CHECK(VTDecompressionSessionWaitForAsynchronousFrames(dec) == noErr);
        VTDecompressionSessionInvalidate(dec);
        CFRelease(dec);
    }
    CFRelease(dest_attrs);
}

static CVPixelBufferRef find_decoded_by_pts(const decode_sink *d, CMTime target)
{
    for (unsigned i = 0; i < d->count; ++i)
        if (CMTimeCompare(d->pts[i], target) == 0) return d->frames[i];
    return NULL;
}

static VTCompressionSessionRef create_session_by_id(FourCharCode codec, CFStringRef id, int w, int h, sample_sink *sink)
{
    const void *keys[] = { kVTVideoEncoderSpecification_EncoderID };
    const void *values[] = { id };
    CFDictionaryRef spec = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    VTCompressionSessionRef session = NULL;
    OSStatus st = VTCompressionSessionCreate(NULL, w, h, codec, spec, NULL, NULL, sink_callback, sink, &session);
    CFRelease(spec);
    REQUIRE(st == noErr && session);
    sink->session = session;
    sink->hevc = (codec == kCMVideoCodecType_HEVC);
    return session;
}

static CFDictionaryRef force_keyframe_dict(bool force)
{
    const void *k[] = { kVTEncodeFrameOptionKey_ForceKeyFrame };
    const void *v[] = { force ? kCFBooleanTrue : kCFBooleanFalse };
    return CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

// ---- Software backend round-trip & property tests -------------------------------------------------------------------

static void test_sw_codec(FourCharCode codec, CFStringRef id)
{
    const int w = 320, h = 240;
    const char *tag = (codec == kCMVideoCodecType_HEVC) ? "hvc1" : "avc1";

    // 1. No-reorder RealTime round trip + exact MaxKeyFrameInterval GOP cadence + PSNR.
    {
        sample_sink sink = { .query_prop_in_callback = true };
        VTCompressionSessionRef s = create_session_by_id(codec, id, w, h, &sink);

        CFTypeRef got = NULL;
        CHECK(VTSessionCopyProperty(s, CFSTR(BSV_ENCVT_BACKEND_KEY), NULL, &got) == noErr && got == kCFBooleanTrue);
        if (got) CFRelease(got);
        got = NULL;
        CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &got) == noErr && got == kCFBooleanFalse);
        if (got) CFRelease(got);

        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse) == noErr);
        set_and_verify_number(s, kVTCompressionPropertyKey_ExpectedFrameRate, 30);
        set_and_verify_number(s, kVTCompressionPropertyKey_AverageBitRate, 2000000);
        set_and_verify_number(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, 8);
        CHECK(VTCompressionSessionPrepareToEncodeFrames(s) == noErr);

        CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(s);
        REQUIRE(pool);
        enum { N = 20 };
        CVPixelBufferRef inputs[N];
        for (unsigned i = 0; i < N; ++i) {
            inputs[i] = make_nv12_frame(pool, w, h, i, false);
            unsigned prev = sink.count;
            CMTime pts = CMTimeMake((int64_t)i * 3000, 90000);
            CMTime dur = CMTimeMake(3000, 90000);
            CHECK(VTCompressionSessionEncodeFrame(s, inputs[i], pts, dur, NULL, (void *)(uintptr_t)(1000 + i), NULL) == noErr);
            // Low-latency no-reorder mode must emit each sample synchronously before EncodeFrame returns.
            CHECK(sink.count == prev + 1);
        }
        CHECK(VTCompressionSessionCompleteFrames(s, kCMTimeIndefinite) == noErr);
        REQUIRE(sink.count == N && sink.errors == 0);

        for (unsigned i = 0; i < N; ++i) {
            CMTime want_pts = CMTimeMake((int64_t)i * 3000, 90000);
            CHECK(sink.refcons[i] == 1000 + i);
            CHECK(CMTimeCompare(sink.pts[i], want_pts) == 0);
            CHECK(sink.pts[i].timescale == 90000);
            CHECK(CMTimeCompare(sink.pts[i], sink.dts[i]) == 0);
            if (i > 0) CHECK(CMTimeCompare(sink.dts[i], sink.dts[i - 1]) > 0);
            CHECK(sink.is_depended_on[i]);
            CHECK(sink.is_sync[i] == (i % 8 == 0));
        }

        decode_sink dec = { 0 };
        decode_all_samples(&sink, &dec);
        CHECK(dec.count == N && dec.errors == 0);
        double min_psnr = 99.0;
        for (unsigned i = 0; i < N; ++i) {
            CVPixelBufferRef out = find_decoded_by_pts(&dec, CMTimeMake((int64_t)i * 3000, 90000));
            REQUIRE(out);
            double psnr = compute_luma_psnr(inputs[i], out);
            if (psnr < min_psnr) min_psnr = psnr;
            CVPixelBufferRelease(inputs[i]);
        }
        fprintf(stderr, "sw %s no-reorder GOP=8 round-trip: %u/%u decoded, min luma PSNR=%.2f dB\n",
                tag, dec.count, N, min_psnr);
        CHECK(min_psnr >= 30.0);

        decode_sink_clear(&dec);
        sink_clear(&sink);
        VTCompressionSessionInvalidate(s);
        CFRelease(s);
    }

    // 2. MaxKeyFrameIntervalDuration (0.5 s at 20 fps -> IDR every 10 frames) + ForceKeyFrame override.
    {
        sample_sink sink = { 0 };
        VTCompressionSessionRef s = create_session_by_id(codec, id, w, h, &sink);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse) == noErr);
        set_and_verify_number(s, kVTCompressionPropertyKey_ExpectedFrameRate, 20);
        set_and_verify_number(s, kVTCompressionPropertyKey_AverageBitRate, 1500000);
        set_and_verify_number(s, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, 0.5);

        CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(s);
        REQUIRE(pool);
        for (unsigned i = 0; i < 22; ++i) {
            CVPixelBufferRef pb = make_nv12_frame(pool, w, h, i, false);
            CHECK(VTCompressionSessionEncodeFrame(s, pb, CMTimeMake((int64_t)i, 20), CMTimeMake(1, 20), NULL, NULL, NULL) == noErr);
            CVPixelBufferRelease(pb);
        }
        REQUIRE(sink.count == 22 && sink.errors == 0);
        for (unsigned i = 0; i < 22; ++i)
            CHECK(sink.is_sync[i] == (i % 10 == 0));

        // Reconfigure to long GOP (120) and verify per-frame ForceKeyFrame produces immediate IDRs at 25 and 29.
        set_and_verify_number(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, 120);
        CFDictionaryRef force_yes = force_keyframe_dict(true);
        CFDictionaryRef force_no = force_keyframe_dict(false);
        for (unsigned i = 22; i < 34; ++i) {
            CVPixelBufferRef pb = make_nv12_frame(pool, w, h, i, false);
            CFDictionaryRef props = (i == 25 || i == 29) ? force_yes : force_no;
            CHECK(VTCompressionSessionEncodeFrame(s, pb, CMTimeMake((int64_t)i, 20), CMTimeMake(1, 20), props, NULL, NULL) == noErr);
            CVPixelBufferRelease(pb);
        }
        CFRelease(force_yes);
        CFRelease(force_no);
        REQUIRE(sink.count == 34 && sink.errors == 0);
        // Frame 22 starts the reconfigured GOP=120 epoch; frames 25 and 29 are forced IDRs; all others are P-frames.
        for (unsigned i = 22; i < 34; ++i)
            CHECK(sink.is_sync[i] == (i == 22 || i == 25 || i == 29));

        decode_sink dec = { 0 };
        decode_all_samples(&sink, &dec);
        CHECK(dec.count == 34 && dec.errors == 0);
        decode_sink_clear(&dec);
        sink_clear(&sink);
        VTCompressionSessionInvalidate(s);
        CFRelease(s);
    }

    // 3. AllowFrameReordering = true (with RealTime = false): B-frames emitted, PTS != DTS, full decode round trip.
    {
        sample_sink sink = { 0 };
        VTCompressionSessionRef s = create_session_by_id(codec, id, w, h, &sink);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanTrue) == noErr);
        CFTypeRef reord = NULL;
        CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, NULL, &reord) == noErr && reord == kCFBooleanTrue);
        if (reord) CFRelease(reord);
        set_and_verify_number(s, kVTCompressionPropertyKey_ExpectedFrameRate, 30);
        set_and_verify_number(s, kVTCompressionPropertyKey_AverageBitRate, 1500000);
        set_and_verify_number(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, 30);

        CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(s);
        REQUIRE(pool);
        for (unsigned i = 0; i < 12; ++i) {
            CVPixelBufferRef pb = make_nv12_frame(pool, w, h, i, false);
            CHECK(VTCompressionSessionEncodeFrame(s, pb, CMTimeMake((int64_t)i, 30), CMTimeMake(1, 30),
                                                  NULL, (void *)(uintptr_t)i, NULL) == noErr);
            CVPixelBufferRelease(pb);
        }
        CHECK(VTCompressionSessionCompleteFrames(s, kCMTimeIndefinite) == noErr);
        REQUIRE(sink.count == 12 && sink.errors == 0);

        unsigned reordered = 0, b_disposable = 0;
        for (unsigned i = 0; i < 12; ++i) {
            CHECK(CMTimeCompare(sink.pts[i], CMTimeMake((int64_t)sink.refcons[i], 30)) == 0);
            CHECK(CMTimeCompare(sink.dts[i], sink.pts[i]) <= 0);
            if (i > 0) CHECK(CMTimeCompare(sink.dts[i], sink.dts[i - 1]) > 0);
            if (CMTimeCompare(sink.pts[i], sink.dts[i]) != 0) ++reordered;
            if (!sink.is_depended_on[i]) ++b_disposable;
        }
        CHECK(reordered > 0 && b_disposable > 0);

        decode_sink dec = { 0 };
        decode_all_samples(&sink, &dec);
        CHECK(dec.count == 12 && dec.errors == 0);
        decode_sink_clear(&dec);
        sink_clear(&sink);
        VTCompressionSessionInvalidate(s);
        CFRelease(s);
    }

    // 4. Dynamic AverageBitRate reconfiguration mid-session (250 kbps -> 3.5 Mbps) + full decode.
    {
        sample_sink sink = { 0 };
        VTCompressionSessionRef s = create_session_by_id(codec, id, w, h, &sink);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse) == noErr);
        set_and_verify_number(s, kVTCompressionPropertyKey_ExpectedFrameRate, 30);
        set_and_verify_number(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, 15);
        set_and_verify_number(s, kVTCompressionPropertyKey_AverageBitRate, 250000);

        CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(s);
        REQUIRE(pool);
        for (unsigned i = 0; i < 30; ++i) {
            CVPixelBufferRef pb = make_nv12_frame(pool, w, h, i, true);
            CHECK(VTCompressionSessionEncodeFrame(s, pb, CMTimeMake((int64_t)i, 30), CMTimeMake(1, 30), NULL, NULL, NULL) == noErr);
            CVPixelBufferRelease(pb);
        }
        set_and_verify_number(s, kVTCompressionPropertyKey_AverageBitRate, 3500000);
        for (unsigned i = 30; i < 60; ++i) {
            CVPixelBufferRef pb = make_nv12_frame(pool, w, h, i, true);
            CHECK(VTCompressionSessionEncodeFrame(s, pb, CMTimeMake((int64_t)i, 30), CMTimeMake(1, 30), NULL, NULL, NULL) == noErr);
            CVPixelBufferRelease(pb);
        }
        REQUIRE(sink.count == 60 && sink.errors == 0);
        size_t bytes_low = 0, bytes_high = 0;
        for (unsigned i = 0; i < 30; ++i) bytes_low += sink.byte_sizes[i];
        for (unsigned i = 30; i < 60; ++i) bytes_high += sink.byte_sizes[i];
        fprintf(stderr, "sw %s bitrate reconfig: 250kbps=%zu bytes, 3.5Mbps=%zu bytes\n", tag, bytes_low, bytes_high);
        CHECK(bytes_high > bytes_low * 2);

        decode_sink dec = { 0 };
        decode_all_samples(&sink, &dec);
        CHECK(dec.count == 60 && dec.errors == 0);
        decode_sink_clear(&dec);
        sink_clear(&sink);
        VTCompressionSessionInvalidate(s);
        CFRelease(s);
    }

    // 5. Hecate native_vt_encoder.mm property sequence + 32BGRA input conversion + colour extensions.
    {
        sample_sink sink = { 0 };
        VTCompressionSessionRef s = create_session_by_id(codec, id, w, h, &sink);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse) == noErr);
        CFNumberRef fps = num_i32(90), br = num_i32(10000000), gop = num_i32(INT_MAX), delay = num_i32(1);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_ExpectedFrameRate, fps) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AverageBitRate, br) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, gop) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxFrameDelayCount, delay) == noErr);
        CFRelease(fps); CFRelease(br); CFRelease(gop); CFRelease(delay);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_ProfileLevel,
                                   codec == kCMVideoCodecType_HEVC ? kVTProfileLevel_HEVC_Main_AutoLevel
                                                                   : kVTProfileLevel_H264_High_AutoLevel) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, kCFBooleanTrue) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, kCFBooleanFalse) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2) == noErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2) == noErr);
        CHECK(VTCompressionSessionPrepareToEncodeFrames(s) == noErr);

        for (unsigned i = 0; i < 6; ++i) {
            CVPixelBufferRef bgra = make_bgra_frame(w, h, i);
            CHECK(VTCompressionSessionEncodeFrame(s, bgra, CMTimeMake((int64_t)i, 90), CMTimeMake(1, 90), NULL, NULL, NULL) == noErr);
            CVPixelBufferRelease(bgra);
        }
        REQUIRE(sink.count == 6 && sink.errors == 0);
        CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sink.samples[0]);
        CFDictionaryRef ext = CMFormatDescriptionGetExtensions(fmt);
        REQUIRE(ext);
        CHECK(CFDictionaryGetValue(ext, kCMFormatDescriptionExtension_ColorPrimaries) == kCVImageBufferColorPrimaries_ITU_R_709_2);
        CHECK(CFDictionaryGetValue(ext, kCMFormatDescriptionExtension_TransferFunction) == kCVImageBufferTransferFunction_ITU_R_709_2);
        CHECK(CFDictionaryGetValue(ext, kCMFormatDescriptionExtension_YCbCrMatrix) == kCVImageBufferYCbCrMatrix_ITU_R_709_2);

        decode_sink dec = { 0 };
        decode_all_samples(&sink, &dec);
        CHECK(dec.count == 6 && dec.errors == 0);
        decode_sink_clear(&dec);
        sink_clear(&sink);
        VTCompressionSessionInvalidate(s);
        CFRelease(s);
    }
}

typedef struct {
    void (*reset)(void);
    void (*set_fail_init)(int);
    void (*snapshot)(bsv_mock_va_snapshot *);
} mock_va_fns;

// Exercises the full parsecd-150-105c.dylib VTCompressionSession + VTDecompressionSession
// contract: hardware/software encoderSpecification with EnableLowLatencyRateControl,
// sourceImageBufferAttributes (Width, Height, 32BGRA, Metal/OpenGL compatibility), every
// Parsec VTSessionSetProperty/VTSessionCopyProperty key (MaxFrameDelayCount=0, AllowOpenGOP,
// RealTime, AllowFrameReordering, MaxKeyFrameIntervalDuration=INT_MAX, MaxKeyFrameInterval,
// ExpectedFrameRate, MaximumRealTimeFrameRate, ProfileLevel + HEVC_Main10 refusal,
// MaxAllowedFrameQP static + dynamic, PrioritizeEncodingSpeedOverQuality, AverageBitRate +
// 4-element DataRateLimits, PixelTransferProperties={RealTime:true}, NumberOfPendingFrames),
// PrepareToEncodeFrames, GetPixelBufferPool, and CVPixelBufferCreateWithIOSurface for both
// 32BGRA and 420v IOSurfaces (#773, #932, #933).
static void parsec_session_contract(FourCharCode codec, bool hw_va, const mock_va_fns *mock)
{
    const bool hevc = (codec == kCMVideoCodecType_HEVC);
    const int w = 320, h = 240;
    if (mock) mock->reset();

    // Step 1: parsecd vte_init first probes EnableLowLatencyRateControl=true without EncoderID;
    // on Intel Macs without AppleAVE VCPRateControlSession refuses (-12902) and parsecd retries
    // after CFDictionaryRemoveValue(EnableLowLatencyRateControl), whereas on Apple Silicon
    // development hosts VideoProcessing wraps ave.{avc,hevc}. Exercise that exact two-step probe
    // and then bind our registered org.bigsurf.videoencoder.{avc1,hvc1} session.
    if (hw_va) {
        const void *pk[] = {
            kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
            kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
        };
        const void *pv[] = { kCFBooleanTrue, kCFBooleanTrue, kCFBooleanTrue };
        CFDictionaryRef probe_spec = CFDictionaryCreate(NULL, pk, pv, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        VTCompressionSessionRef probe_s = NULL;
        OSStatus pst = VTCompressionSessionCreate(NULL, w, h, codec, probe_spec, NULL, NULL, sink_callback, NULL, &probe_s);
        CFRelease(probe_spec);
        CHECK(pst == noErr || pst == kVTParameterErr || pst == kVTCouldNotFindVideoEncoderErr);
        if (probe_s) {
            VTCompressionSessionInvalidate(probe_s);
            CFRelease(probe_s);
        }
        if (mock) mock->reset();
    }

    CFStringRef id = hevc ? CFSTR(BSV_ENCVT_HEVC_ID) : CFSTR(BSV_ENCVT_H264_ID);
    CFBooleanRef want_hw = hw_va ? kCFBooleanTrue : kCFBooleanFalse;
    const void *sk[] = {
        kVTVideoEncoderSpecification_EncoderID,
        kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
        kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
        kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
    };
    const void *sv[] = { id, want_hw, want_hw, kCFBooleanFalse };
    CFDictionaryRef spec = CFDictionaryCreate(NULL, sk, sv, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    // parsecd vte_init builds sourceImageBufferAttributes with Width, Height, 32BGRA, and
    // MetalCompatibility (or OpenGL/OpenGLTextureCache compatibility).
    CFNumberRef attr_w = num_i32(w), attr_h = num_i32(h), attr_pf = num_i32(kCVPixelFormatType_32BGRA);
    const void *ak[] = {
        kCVPixelBufferWidthKey,
        kCVPixelBufferHeightKey,
        kCVPixelBufferPixelFormatTypeKey,
        kCVPixelBufferMetalCompatibilityKey,
        kCVPixelBufferOpenGLCompatibilityKey,
        kCVPixelBufferOpenGLTextureCacheCompatibilityKey,
    };
    const void *av[] = { attr_w, attr_h, attr_pf, kCFBooleanTrue, kCFBooleanTrue, kCFBooleanTrue };
    CFDictionaryRef src_attrs = CFDictionaryCreate(NULL, ak, av, 6, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(attr_w); CFRelease(attr_h); CFRelease(attr_pf);

    sample_sink sink = { .hevc = hevc, .query_prop_in_callback = true };
    VTCompressionSessionRef s = NULL;
    REQUIRE(VTCompressionSessionCreate(NULL, w, h, codec, spec, src_attrs, NULL, sink_callback, &sink, &s) == noErr && s);
    CFRelease(spec);
    CFRelease(src_attrs);
    sink.session = s;

    // Enable low-latency rate control directly on the session and verify readback.
    CHECK(VTSessionSetProperty(s, kVTVideoEncoderSpecification_EnableLowLatencyRateControl, kCFBooleanTrue) == noErr);
    CFTypeRef got = NULL;
    CHECK(VTSessionCopyProperty(s, kVTVideoEncoderSpecification_EnableLowLatencyRateControl, NULL, &got) == noErr &&
          got == kCFBooleanTrue);
    if (got) { CFRelease(got); got = NULL; }

    // MaxFrameDelayCount: parsecd tries 0 first (synchronous zero-delay), before 1..6.
    CFNumberRef delay_bad = num_i32(-2), delay0 = num_i32(0);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxFrameDelayCount, delay_bad) == kVTParameterErr);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxFrameDelayCount, delay0) == noErr);
    CFRelease(delay_bad); CFRelease(delay0);
    int d_read = -99;
    CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_MaxFrameDelayCount, NULL, &got) == noErr &&
          got && CFNumberGetValue(got, kCFNumberIntType, &d_read) && d_read == 0);
    if (got) { CFRelease(got); got = NULL; }

    // AllowOpenGOP (false and true both succeed; closed-GOP encoder reports false), RealTime, AllowFrameReordering.
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowOpenGOP, kCFBooleanFalse) == noErr);
    CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_AllowOpenGOP, NULL, &got) == noErr && got == kCFBooleanFalse);
    if (got) { CFRelease(got); got = NULL; }
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowOpenGOP, kCFBooleanTrue) == noErr);
    CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_AllowOpenGOP, NULL, &got) == noErr && got == kCFBooleanFalse);
    if (got) { CFRelease(got); got = NULL; }
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) == noErr);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse) == noErr);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanTrue) != noErr);

    // Infinite GOP settings from parsecd (0x7fffffff duration and frame interval, plus 0).
    CFNumberRef inf_gop = num_i32(INT_MAX), zero_gop = num_i32(0);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, inf_gop) == noErr);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, inf_gop) == noErr);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, zero_gop) == noErr);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, zero_gop) == noErr);
    CFRelease(inf_gop); CFRelease(zero_gop);
    set_and_verify_number(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, 60);
    set_and_verify_number(s, kVTCompressionPropertyKey_ExpectedFrameRate, 60);

    // MaximumRealTimeFrameRate (CFNumber, macOS 15+).
    if (__builtin_available(macOS 15.0, *)) {
        CFNumberRef neg = num_f64(-1.0);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaximumRealTimeFrameRate, neg) == kVTParameterErr);
        CFRelease(neg);
        set_and_verify_number(s, kVTCompressionPropertyKey_MaximumRealTimeFrameRate, 120.0);
    }

    // ProfileLevel: HEVC_Main10_AutoLevel is cleanly declined on the 8-bit encoder; Main/High succeed.
    if (hevc) {
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_HEVC_Main10_AutoLevel) == kVTPropertyNotSupportedErr);
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_HEVC_Main_AutoLevel) == noErr);
    } else {
        CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel) == noErr);
    }

    // MaxAllowedFrameQP: 1..51 accepted and mapped to AVCodecContext.qmax / VA max_qp; 0 and 52 refused.
    CFNumberRef qp_low = num_i32(0), qp_high = num_i32(52), qp_init = num_i32(38);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxAllowedFrameQP, qp_low) == kVTParameterErr);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxAllowedFrameQP, qp_high) == kVTParameterErr);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxAllowedFrameQP, qp_init) == noErr);
    CFRelease(qp_low); CFRelease(qp_high); CFRelease(qp_init);
    int qp_got = 0;
    CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_MaxAllowedFrameQP, NULL, &got) == noErr &&
          got && CFNumberGetValue(got, kCFNumberIntType, &qp_got) && qp_got == 38);
    if (got) { CFRelease(got); got = NULL; }

    // PrioritizeEncodingSpeedOverQuality.
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, kCFBooleanTrue) == noErr);
    CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, NULL, &got) == noErr &&
          got == kCFBooleanTrue);
    if (got) { CFRelease(got); got = NULL; }

    // parsecd vte_update_bitrate: AverageBitRate=10 Mbps + 4-element DataRateLimits [312500, 0.25, 1250000, 1.0].
    set_and_verify_number(s, kVTCompressionPropertyKey_AverageBitRate, 10000000);
    CFNumberRef dr_b0 = num_i32(312500), dr_s0 = num_f64(0.25), dr_b1 = num_i32(1250000), dr_s1 = num_f64(1.0);
    const void *dr_odd_v[] = { dr_b0, dr_s0, dr_b1 };
    CFArrayRef dr_odd = CFArrayCreate(NULL, dr_odd_v, 3, &kCFTypeArrayCallBacks);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_DataRateLimits, dr_odd) == kVTParameterErr);
    CFRelease(dr_odd);
    const void *dr_v[] = { dr_b0, dr_s0, dr_b1, dr_s1 };
    CFArrayRef dr_limits = CFArrayCreate(NULL, dr_v, 4, &kCFTypeArrayCallBacks);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_DataRateLimits, dr_limits) == noErr);
    CFRelease(dr_limits);
    CFRelease(dr_b0); CFRelease(dr_s0); CFRelease(dr_b1); CFRelease(dr_s1);
    CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_DataRateLimits, NULL, &got) == noErr &&
          got && CFGetTypeID(got) == CFArrayGetTypeID() && CFArrayGetCount(got) == 4);
    if (got) { CFRelease(got); got = NULL; }

    // PixelTransferProperties = { kVTPixelTransferPropertyKey_RealTime: kCFBooleanTrue }.
    const void *pt_k[] = { kVTPixelTransferPropertyKey_RealTime };
    const void *pt_v[] = { kCFBooleanTrue };
    CFDictionaryRef pt_dict = CFDictionaryCreate(NULL, pt_k, pt_v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_PixelTransferProperties, pt_dict) == noErr);
    CFRelease(pt_dict);
    CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_PixelTransferProperties, NULL, &got) == noErr &&
          got && CFGetTypeID(got) == CFDictionaryGetTypeID() &&
          CFDictionaryGetValue(got, kVTPixelTransferPropertyKey_RealTime) == kCFBooleanTrue);
    if (got) { CFRelease(got); got = NULL; }

    // PrepareToEncodeFrames + GetPixelBufferPool (IOSurface-backed 32BGRA pool buffer).
    CHECK(VTCompressionSessionPrepareToEncodeFrames(s) == noErr);
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(s);
    REQUIRE(pool != NULL);
    CVPixelBufferRef pool_pb = NULL;
    REQUIRE(CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pool_pb) == kCVReturnSuccess && pool_pb);
    CHECK(CVPixelBufferGetIOSurface(pool_pb) != NULL);
    CVPixelBufferRelease(pool_pb);

    // Encode 4 IOSurface-backed frames (frames 0..1: 32BGRA IOSurface; frames 2..3: 420v IOSurface),
    // updating MaxAllowedFrameQP dynamically after frame 1 without triggering a mid-GOP IDR reset.
    CVPixelBufferRef nv12_refs[2] = { NULL, NULL };
    for (unsigned i = 0; i < 4; ++i) {
        IOSurfaceRef surf = NULL;
        CVPixelBufferRef pb = (i < 2)
            ? make_iosurface_bgra_frame(w, h, i, &surf)
            : make_iosurface_nv12_frame(w, h, i, &surf);
        unsigned prev = sink.count;
        CHECK(VTCompressionSessionEncodeFrame(s, pb, CMTimeMake((int64_t)i, 60), CMTimeMake(1, 60),
                                              NULL, (void *)(uintptr_t)(500 + i), NULL) == noErr);
        CHECK(sink.count == prev + 1);

        int pending = -1;
        CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_NumberOfPendingFrames, NULL, &got) == noErr &&
              got && CFNumberGetValue(got, kCFNumberIntType, &pending) && pending == 0);
        if (got) { CFRelease(got); got = NULL; }

        if (i == 1) {
            CFNumberRef qp_dyn = num_i32(42);
            CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxAllowedFrameQP, qp_dyn) == noErr);
            CFRelease(qp_dyn);
            int qp_after = 0;
            CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_MaxAllowedFrameQP, NULL, &got) == noErr &&
                  got && CFNumberGetValue(got, kCFNumberIntType, &qp_after) && qp_after == 42);
            if (got) { CFRelease(got); got = NULL; }
        }

        if (i >= 2 && !hw_va) {
            nv12_refs[i - 2] = pb;
        } else {
            CVPixelBufferRelease(pb);
        }
        CFRelease(surf);
    }

    CHECK(VTCompressionSessionCompleteFrames(s, kCMTimeIndefinite) == noErr);
    REQUIRE(sink.count == 4 && sink.errors == 0);
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(sink.refcons[i] == 500 + i);
        CHECK(CMTimeCompare(sink.pts[i], sink.dts[i]) == 0);
        CHECK(sink.is_sync[i] == (i == 0));
    }

    if (!hw_va) {
        // Exercise Parsec's VTDecompressionSession symbols alongside full round-trip decode.
        (void)VTIsHardwareDecodeSupported(codec);
        const void *dsk[] = {
            kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder,
            kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder,
        };
        const void *dsv[] = { kCFBooleanTrue, kCFBooleanFalse };
        CFDictionaryRef dec_spec = CFDictionaryCreate(NULL, dsk, dsv, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        int32_t nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        CFNumberRef pf_num = num_i32(nv12);
        const void *dak[] = { kCVPixelBufferPixelFormatTypeKey };
        const void *dav[] = { pf_num };
        CFDictionaryRef dest_attrs = CFDictionaryCreate(NULL, dak, dav, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFRelease(pf_num);

        decode_sink dec = { 0 };
        VTDecompressionOutputCallbackRecord cb = { .decompressionOutputCallback = dec_callback, .decompressionOutputRefCon = &dec };
        VTDecompressionSessionRef ds = NULL;
        CMFormatDescriptionRef fmt0 = CMSampleBufferGetFormatDescription(sink.samples[0]);
        REQUIRE(VTDecompressionSessionCreate(NULL, fmt0, dec_spec, dest_attrs, &cb, &ds) == noErr && ds);
        CFRelease(dec_spec);
        CFRelease(dest_attrs);

        CFNumberRef tc = num_i32(1);
        (void)VTSessionSetProperty(ds, kVTDecompressionPropertyKey_ThreadCount, tc);
        CFRelease(tc);
        CFTypeRef hw_dec = NULL;
        if (VTSessionCopyProperty(ds, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hw_dec) == noErr && hw_dec)
            CFRelease(hw_dec);

        for (unsigned i = 0; i < 4; ++i) {
            VTDecodeInfoFlags info = 0;
            CHECK(VTDecompressionSessionDecodeFrame(ds, sink.samples[i], 0, NULL, &info) == noErr);
        }
        CHECK(VTDecompressionSessionFinishDelayedFrames(ds) == noErr);
        CHECK(VTDecompressionSessionWaitForAsynchronousFrames(ds) == noErr);
        VTDecompressionSessionInvalidate(ds);
        CFRelease(ds);

        CHECK(dec.count == 4 && dec.errors == 0);
        for (unsigned k = 0; k < 2; ++k) {
            CVPixelBufferRef out = find_decoded_by_pts(&dec, CMTimeMake((int64_t)(k + 2), 60));
            REQUIRE(out != NULL);
            CHECK(compute_luma_psnr(nv12_refs[k], out) >= 30.0);
            CVPixelBufferRelease(nv12_refs[k]);
        }
        decode_sink_clear(&dec);
    }

    VTCompressionSessionInvalidate(s);
    CFRelease(s);
    sink_clear(&sink);

    if (hw_va && mock) {
        bsv_mock_va_snapshot snap;
        mock->snapshot(&snap);
        CHECK(snap.pic_count == 4 && snap.pictures_submitted == 4);
        CHECK(snap.displays_opened == 1 && snap.displays_terminated == 1);
        CHECK(snap.configs_created == snap.configs_destroyed);
        CHECK(snap.contexts_created == 1 && snap.contexts_destroyed == 1);
        CHECK(snap.surfaces_created > 0 && snap.surfaces_created == snap.surfaces_destroyed);
        CHECK(snap.buffers_created > 0 && snap.buffers_created == snap.buffers_destroyed);
        for (unsigned i = 0; i < 4; ++i) {
            CHECK(snap.pics[i].max_qp == 38);
            CHECK(snap.pics[i].bits_per_second == 10000000);
            CHECK(snap.pics[i].hrd_buffer_size == 2500000);
            CHECK(snap.pics[i].ip_period == 1);
            CHECK(snap.pics[i].is_idr == (i == 0));
            CHECK(snap.pics[i].surface_y0 != 0);
        }
    }
}

static int run_sw_suite(void *lib)
{
    CHECK(api->backend_available);
    CHECK(count_listed(NULL, NULL, NULL) == 0);
    direct_factory_checks(lib, false);
    REQUIRE(api->reg(BSV_ENCVT_SW, NULL, NULL, test_log) == BSV_ENCVT_CODECS);
    CHECK(count_listed(CFSTR(BSV_ENCVT_H264_ID), CFSTR(BSV_ENCVT_HEVC_ID), kCFBooleanFalse) == 2);
    CHECK(api->reg(BSV_ENCVT_SW, NULL, NULL, test_log) == BSV_ENCVT_CODECS);
    direct_factory_checks(lib, true);

    test_sw_codec(kCMVideoCodecType_H264, CFSTR(BSV_ENCVT_H264_ID));
    test_sw_codec(kCMVideoCodecType_HEVC, CFSTR(BSV_ENCVT_HEVC_ID));
    parsec_session_contract(kCMVideoCodecType_H264, false, NULL);
    parsec_session_contract(kCMVideoCodecType_HEVC, false, NULL);

    bsv_encvt_counts c;
    api->counts(&c);
    printf("sw: created=%llu finalized=%llu frames_in=%llu samples_out=%llu keyframes_out=%llu reconfigs=%llu errors=%llu\n",
           (unsigned long long)c.created, (unsigned long long)c.finalized,
           (unsigned long long)c.frames_in, (unsigned long long)c.samples_out,
           (unsigned long long)c.keyframes_out, (unsigned long long)c.reconfigs,
           (unsigned long long)c.encode_errors);
    CHECK(c.created == c.finalized && c.created == c.invalidated);
    CHECK(c.encode_errors == 0 && c.samples_out == c.frames_in && c.keyframes_out >= 16);
    printf("vtenc_test: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}

// ---- Hardware libva backend tests over bsv_mock_va ------------------------------------------------------------------

static void test_va_codec(FourCharCode codec, const mock_va_fns *mock)
{
    const bool hevc = (codec == kCMVideoCodecType_HEVC);
    const int w = 320, h = 240;
    mock->reset();

    // Passing RequireHardwareAcceleratedVideoEncoder=true + EnableLowLatencyRateControl=false
    // (matching Hecate's native_vt_encoder.mm standard hardware specification) alongside
    // EncoderID verifies that VideoToolbox accepts our VA registration as hardware-accelerated
    // (on SW the same specification is refused) without colliding with Apple Silicon's
    // built-in ave.hevc on arm64 development hosts.
    CFStringRef id = hevc ? CFSTR(BSV_ENCVT_HEVC_ID) : CFSTR(BSV_ENCVT_H264_ID);
    const void *sk[] = {
        kVTVideoEncoderSpecification_EncoderID,
        kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
        kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
    };
    const void *sv[] = { id, kCFBooleanTrue, kCFBooleanFalse };
    CFDictionaryRef spec = CFDictionaryCreate(NULL, sk, sv, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    sample_sink sink = { .hevc = hevc, .query_prop_in_callback = true };
    VTCompressionSessionRef s = NULL;
    REQUIRE(VTCompressionSessionCreate(NULL, w, h, codec, spec, NULL, NULL, sink_callback, &sink, &s) == noErr && s);
    CFRelease(spec);
    sink.session = s;

    CFTypeRef got = NULL;
    CHECK(VTSessionCopyProperty(s, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &got) == noErr && got == kCFBooleanTrue);
    if (got) CFRelease(got);
    got = NULL;
    CHECK(VTSessionCopyProperty(s, CFSTR(BSV_ENCVT_BACKEND_KEY), NULL, &got) == noErr && got == kCFBooleanTrue);
    if (got) CFRelease(got);

    // VA backend enforces IDR+P low-latency no-reorder mode.
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanTrue) != noErr);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse) == noErr);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) == noErr);
    set_and_verify_number(s, kVTCompressionPropertyKey_ExpectedFrameRate, 60);
    set_and_verify_number(s, kVTCompressionPropertyKey_AverageBitRate, 6000000);
    set_and_verify_number(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, 8);
    CHECK(VTSessionSetProperty(s, kVTCompressionPropertyKey_ProfileLevel,
                               hevc ? kVTProfileLevel_HEVC_Main_AutoLevel
                                    : kVTProfileLevel_H264_High_AutoLevel) == noErr);
    CHECK(VTCompressionSessionPrepareToEncodeFrames(s) == noErr);

    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(s);
    REQUIRE(pool);
    CFDictionaryRef force_yes = force_keyframe_dict(true);
    for (unsigned i = 0; i < 12; ++i) {
        CVPixelBufferRef pb = make_nv12_frame(pool, w, h, i, false);
        CHECK(VTCompressionSessionEncodeFrame(s, pb, CMTimeMake((int64_t)i, 60), CMTimeMake(1, 60),
                                              i == 3 ? force_yes : NULL, (void *)(uintptr_t)i, NULL) == noErr);
        CVPixelBufferRelease(pb);
    }
    CFRelease(force_yes);

    // Dynamic reconfiguration on the live VA session: 12 Mbps and 0.25 s GOP at 60 fps -> 15 frames.
    set_and_verify_number(s, kVTCompressionPropertyKey_AverageBitRate, 12000000);
    set_and_verify_number(s, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, 0.25);
    for (unsigned i = 12; i < 16; ++i) {
        CVPixelBufferRef pb = make_nv12_frame(pool, w, h, i, false);
        CHECK(VTCompressionSessionEncodeFrame(s, pb, CMTimeMake((int64_t)i, 60), CMTimeMake(1, 60),
                                              NULL, (void *)(uintptr_t)i, NULL) == noErr);
        CVPixelBufferRelease(pb);
    }
    CHECK(VTCompressionSessionCompleteFrames(s, kCMTimeIndefinite) == noErr);
    REQUIRE(sink.count == 16 && sink.errors == 0);

    for (unsigned i = 0; i < 16; ++i) {
        CHECK(sink.refcons[i] == i);
        CHECK(CMTimeCompare(sink.pts[i], CMTimeMake((int64_t)i, 60)) == 0);
        CHECK(CMTimeCompare(sink.pts[i], sink.dts[i]) == 0);
    }

    VTCompressionSessionInvalidate(s);
    CFRelease(s);
    sink_clear(&sink);

    bsv_mock_va_snapshot snap;
    mock->snapshot(&snap);
    CHECK(snap.pic_count == 16 && snap.pictures_submitted == 16);
    CHECK(snap.displays_opened == 1 && snap.displays_terminated == 1);
    CHECK(snap.configs_created == snap.configs_destroyed);
    CHECK(snap.contexts_created == 2 && snap.contexts_destroyed == 2);
    CHECK(snap.surfaces_created > 0 && snap.surfaces_created == snap.surfaces_destroyed);
    CHECK(snap.buffers_created > 0 && snap.buffers_created == snap.buffers_destroyed);

    for (unsigned i = 0; i < 16; ++i) {
        const bsv_mock_va_pic *p = &snap.pics[i];
        CHECK(p->is_hevc == hevc);
        CHECK(p->profile == (hevc ? (int)VAProfileHEVCMain : (int)VAProfileH264High));
        CHECK(p->ip_period == 1);
        CHECK(p->rc_mode == VA_RC_CBR);
        CHECK(p->slices >= 1);
        CHECK(p->surface_y0 != 0);
        if (i < 12) {
            CHECK(p->intra_period == 8 && p->intra_idr_period == 8);
            CHECK(p->bits_per_second == 6000000);
            // RealTime low-latency VBV window: max(2 frames, 1/10 s) = 600,000 bits (< 1 s = 6,000,000).
            CHECK(p->hrd_buffer_size == 600000);
            // Frame 0 is initial IDR, frame 3 is forced IDR, frame 11 is 3 + 8 GOP IDR.
            CHECK(p->is_idr == (i == 0 || i == 3 || i == 11));
        } else {
            CHECK(p->intra_period == 15 && p->intra_idr_period == 15);
            CHECK(p->bits_per_second == 12000000);
            CHECK(p->hrd_buffer_size == 1200000);
            CHECK(p->is_idr == (i == 12));
        }
    }

    // Fault injection: vaInitialize failure must refuse cleanly with zero leaked VA/CM state.
    mock->reset();
    mock->set_fail_init(1);
    sample_sink fail_sink = { .hevc = hevc };
    VTCompressionSessionRef fs = create_session_by_id(codec,
        hevc ? CFSTR(BSV_ENCVT_HEVC_ID) : CFSTR(BSV_ENCVT_H264_ID), 64, 48, &fail_sink);
    CVPixelBufferPoolRef fpool = VTCompressionSessionGetPixelBufferPool(fs);
    REQUIRE(fpool);
    CVPixelBufferRef fpb = make_nv12_frame(fpool, 64, 48, 0, false);
    OSStatus fst = VTCompressionSessionEncodeFrame(fs, fpb, CMTimeMake(0, 60), CMTimeMake(1, 60), NULL, NULL, NULL);
    CHECK(VTCompressionSessionCompleteFrames(fs, kCMTimeIndefinite) == noErr);
    CHECK(fst == kVTVideoEncoderNotAvailableNowErr ||
          (fst == noErr && fail_sink.errors == 1 && fail_sink.last_error == kVTVideoEncoderNotAvailableNowErr));
    CHECK(fail_sink.count == 0);
    CVPixelBufferRelease(fpb);
    VTCompressionSessionInvalidate(fs);
    CFRelease(fs);
    sink_clear(&fail_sink);
    mock->set_fail_init(0);
}

static int run_va_suite(const char *va_lib, const char *drm_device)
{
    void *mock_handle = dlopen(va_lib, RTLD_NOW | RTLD_LOCAL);
    if (!mock_handle) { fprintf(stderr, "dlopen mock va %s: %s\n", va_lib, dlerror()); return 1; }
    mock_va_fns mock = {
        .reset = (void (*)(void))dlsym(mock_handle, "bsv_mock_va_reset"),
        .set_fail_init = (void (*)(int))dlsym(mock_handle, "bsv_mock_va_set_fail_init"),
        .snapshot = (void (*)(bsv_mock_va_snapshot *))dlsym(mock_handle, "bsv_mock_va_get_snapshot"),
    };
    REQUIRE(mock.reset && mock.set_fail_init && mock.snapshot);

    CHECK(count_listed(NULL, NULL, NULL) == 0);
    REQUIRE(api->reg(BSV_ENCVT_VA, va_lib, drm_device, test_log) == BSV_ENCVT_CODECS);
    CHECK(count_listed(CFSTR(BSV_ENCVT_H264_ID), CFSTR(BSV_ENCVT_HEVC_ID), kCFBooleanTrue) == 2);

    test_va_codec(kCMVideoCodecType_H264, &mock);
    test_va_codec(kCMVideoCodecType_HEVC, &mock);
    parsec_session_contract(kCMVideoCodecType_H264, true, &mock);
    parsec_session_contract(kCMVideoCodecType_HEVC, true, &mock);

    bsv_encvt_counts c;
    api->counts(&c);
    printf("va: created=%llu finalized=%llu frames_in=%llu samples_out=%llu keyframes_out=%llu refused=%llu\n",
           (unsigned long long)c.created, (unsigned long long)c.finalized,
           (unsigned long long)c.frames_in, (unsigned long long)c.samples_out,
           (unsigned long long)c.keyframes_out, (unsigned long long)c.encode_refused);
    CHECK(c.created == c.finalized && c.created == c.invalidated);
    CHECK(c.samples_out == 40 && c.keyframes_out == 10 && c.encode_refused == 2 && c.encode_errors == 0);
    printf("vtenc_test: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}

static int run_va_missing_suite(const char *va_lib)
{
    REQUIRE(api->reg(BSV_ENCVT_VA, va_lib, "/nonexistent/bigsurf-renderD999", test_log) == BSV_ENCVT_CODECS);
    sample_sink sink = { 0 };
    VTCompressionSessionRef s = create_session_by_id(kCMVideoCodecType_H264, CFSTR(BSV_ENCVT_H264_ID), 64, 48, &sink);
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(s);
    REQUIRE(pool);
    CVPixelBufferRef pb = make_nv12_frame(pool, 64, 48, 0, false);
    OSStatus st = VTCompressionSessionEncodeFrame(s, pb, CMTimeMake(0, 60), CMTimeMake(1, 60), NULL, NULL, NULL);
    CHECK(VTCompressionSessionCompleteFrames(s, kCMTimeIndefinite) == noErr);
    CHECK(st == kVTVideoEncoderNotAvailableNowErr ||
          (st == noErr && sink.errors == 1 && sink.last_error == kVTVideoEncoderNotAvailableNowErr));
    CHECK(sink.count == 0);
    CVPixelBufferRelease(pb);
    VTCompressionSessionInvalidate(s);
    CFRelease(s);
    sink_clear(&sink);

    bsv_encvt_counts c;
    api->counts(&c);
    CHECK(c.created == c.finalized && c.created == c.invalidated && c.encode_refused == 1);
    printf("vtenc_test: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
    const char *mode = NULL, *lib_path = NULL, *va_lib = NULL, *drm_dev = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--diagnostic") && i + 1 < argc) { mode = "diagnostic"; lib_path = argv[++i]; }
        else if (!strcmp(argv[i], "--backend") && i + 1 < argc) mode = argv[++i];
        else if (!strcmp(argv[i], "--va-lib") && i + 1 < argc) va_lib = argv[++i];
        else if (!strcmp(argv[i], "--drm-device") && i + 1 < argc) drm_dev = argv[++i];
        else if (!lib_path && argv[i][0] != '-') lib_path = argv[i];
        else {
            fprintf(stderr, "usage: vtenc_test (--diagnostic LIB | --backend sw LIB | "
                            "--backend va --va-lib MOCK --drm-device NODE LIB | --backend va-missing --va-lib MOCK LIB)\n");
            return 2;
        }
    }
    if (!mode || !lib_path) {
        fprintf(stderr, "usage: vtenc_test (--diagnostic LIB | --backend sw|va|va-missing ... LIB)\n");
        return 2;
    }

    CHECK(count_listed(NULL, NULL, NULL) == 0);
    void *lib = dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) { fprintf(stderr, "%s\n", dlerror()); return 1; }
    const bsv_encvt_api *(*get)(void) = (const bsv_encvt_api *(*)(void))dlsym(lib, "BSVEncVT_API");
    REQUIRE(get);
    api = get();
    REQUIRE(api && api->version == BSV_ENCVT_API_VERSION);
    CHECK(count_listed(NULL, NULL, NULL) == 0);   // dlopen alone must never register an encoder.

    if (!strcmp(mode, "diagnostic")) return run_diagnostic_suite(lib);
    if (!strcmp(mode, "sw")) return run_sw_suite(lib);
    if (!strcmp(mode, "va") && va_lib && drm_dev) return run_va_suite(va_lib, drm_dev);
    if (!strcmp(mode, "va-missing") && va_lib) return run_va_missing_suite(va_lib);

    fprintf(stderr, "vtenc_test: missing --va-lib / --drm-device for mode %s\n", mode);
    return 2;
}
