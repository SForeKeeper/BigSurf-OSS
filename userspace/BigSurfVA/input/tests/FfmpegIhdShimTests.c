/* SPDX-License-Identifier: MIT */
/* Host integration check over libbsxe_xe_noop_drm_shim.dylib + genuine Lunar
 * Lake iHD_drv_video.so (#781). Verifies that real iHD accepts both BGRA (GPU
 * VPP -> NV12) and CoreVideo 420v (+64 byte offset, direct NV12) IOSurfaces
 * through bva_encoder -> FFmpeg h264_vaapi without CPU pixel copies, reaches
 * coded-buffer readback on the noop shim (where iHD reports ENCODING_ERROR
 * because no media engine executes), and cleans up every IOSurface reference.
 */
#include "bva_ffmpeg.h"
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void set_cf_int(CFMutableDictionaryRef d, CFStringRef key, int value)
{
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &value);
    assert(n != NULL);
    CFDictionarySetValue(d, key, n);
    CFRelease(n);
}

int main(int argc, char **argv)
{
    const char *device = argc > 1 ? argv[1] : "/dev/dri/renderD128";

    /* 1. 1920x1080 BGRA IOSurface -> USER_PTR import -> iHD GPU VPP -> iHD h264_vaapi (40 Mbps). */
    CFMutableDictionaryRef props = CFDictionaryCreateMutable(
        NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    assert(props != NULL);
    set_cf_int(props, kIOSurfaceWidth, 1920);
    set_cf_int(props, kIOSurfaceHeight, 1080);
    set_cf_int(props, kIOSurfaceBytesPerElement, 4);
    set_cf_int(props, kIOSurfaceBytesPerRow, 1920 * 4);
    set_cf_int(props, kIOSurfacePixelFormat, 0x42475241);
    IOSurfaceRef bgra = IOSurfaceCreate(props);
    CFRelease(props);
    assert(bgra != NULL);

    bva_encoder *e = NULL;
    assert(bva_encoder_create(&e, &(bva_encoder_config){
        .device = device, .mbps = 40, .low_power = 0, .async_depth = 1}) == 0);
    int r = bva_encoder_submit_iosurface(e, bgra, NULL, NULL);
    /* Noop DRM shim executes no media hardware, so iHD fails at coded-buffer map. */
    assert(r < 0);
    bva_encoder_stats st = {0};
    bva_encoder_get_stats(e, &st);
    assert(st.imports == 1 && st.vpp_passes == 1 && st.cpu_copies == 0 && st.wait_calls == 1);
    bva_encoder_destroy(&e);
    assert(IOSurfaceGetUseCount(bgra) == 0);
    CFRelease(bgra);

    /* 2. 1920x1088 CoreVideo 420v IOSurface (+64 offset) -> direct USER_PTR -> iHD h264_vaapi (80 Mbps). */
    int w = 1920, h = 1088, fmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef wn = CFNumberCreate(NULL, kCFNumberIntType, &w);
    CFNumberRef hn = CFNumberCreate(NULL, kCFNumberIntType, &h);
    CFNumberRef fn = CFNumberCreate(NULL, kCFNumberIntType, &fmt);
    CFDictionaryRef empty = CFDictionaryCreate(
        NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *keys[] = {
        kCVPixelBufferWidthKey, kCVPixelBufferHeightKey,
        kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferIOSurfacePropertiesKey,
        kCVPixelBufferMetalCompatibilityKey,
    };
    const void *vals[] = {wn, hn, fn, empty, kCFBooleanTrue};
    CFDictionaryRef attrs = CFDictionaryCreate(
        NULL, keys, vals, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferPoolRef pool = NULL;
    CVPixelBufferRef px = NULL;
    assert(CVPixelBufferPoolCreate(NULL, NULL, attrs, &pool) == kCVReturnSuccess);
    assert(CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &px) == kCVReturnSuccess);
    IOSurfaceRef nv12 = CVPixelBufferGetIOSurface(px);
    assert(nv12 != NULL);
    CFRetain(nv12);
    CVPixelBufferRelease(px);
    CVPixelBufferPoolRelease(pool);
    CFRelease(attrs);
    CFRelease(empty);
    CFRelease(fn);
    CFRelease(hn);
    CFRelease(wn);

    assert(bva_encoder_create(&e, &(bva_encoder_config){
        .device = device, .mbps = 80, .low_power = 0, .async_depth = 1}) == 0);
    r = bva_encoder_submit_iosurface(e, nv12, NULL, NULL);
    assert(r < 0);
    bva_encoder_get_stats(e, &st);
    assert(st.imports == 1 && st.vpp_passes == 0 && st.cpu_copies == 0 && st.wait_calls == 1);
    bva_encoder_destroy(&e);
    assert(IOSurfaceGetUseCount(nv12) == 0);
    CFRelease(nv12);

    puts("FfmpegIhdShimTests: genuine iHD accepted BGRA+VPP and 420v direct IOSurface h264_vaapi submissions and cleaned up cleanly");
    return 0;
}
