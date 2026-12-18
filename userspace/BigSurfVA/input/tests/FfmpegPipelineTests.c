/* SPDX-License-Identifier: MIT */
/* Host unit and integration tests for the zero-copy IOSurface -> FFmpeg
 * h264_vaapi pipeline (#781). Runs real production bva_ffmpeg, bva_input,
 * bva_iosurface, libavcodec h264_vaapi, libavutil hwcontext_vaapi, libva, and
 * Darwin IOSurface/CoreVideo against mock_drv_video.so without GPU hardware.
 */
#include "MockVaDriver.h"
#include "bva_ffmpeg.h"
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <assert.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/opt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <va/va_backend.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

static int mock_dpy_valid(VADisplayContextP dpy)
{
    return dpy != NULL && dpy->pDriverContext != NULL;
}

static void mock_dpy_destroy(VADisplayContextP dpy)
{
    if (!dpy)
        return;
    if (dpy->pDriverContext) {
        free(dpy->pDriverContext->drm_state);
        free(dpy->pDriverContext);
    }
    free(dpy);
}

static VAStatus mock_dpy_driver_names(VADisplayContextP dpy, char **drivers, unsigned *num)
{
    (void)dpy;
    if (!drivers || !num || *num == 0)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    drivers[0] = strdup("mock");
    if (!drivers[0])
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    *num = 1;
    return VA_STATUS_SUCCESS;
}

/* Override vaGetDisplayDRM for static libavutil hwcontext_vaapi so "/dev/null"
 * opens a genuine libva VADisplay backed by mock_drv_video.so. */
VADisplay vaGetDisplayDRM(int fd)
{
    if (fd < 0)
        return NULL;
    VADisplayContextP dpy = calloc(1, sizeof(*dpy));
    VADriverContextP drv = calloc(1, sizeof(*drv));
    struct drm_state *drm = calloc(1, sizeof(*drm));
    if (!dpy || !drv || !drm) {
        free(dpy);
        free(drv);
        free(drm);
        return NULL;
    }
    drm->fd = fd;
    drm->auth_type = VA_DRM_AUTH_CUSTOM;
    drv->display_type = VA_DISPLAY_DRM_RENDERNODES;
    drv->drm_state = drm;
    drv->pDisplayContext = dpy;
    dpy->vadpy_magic = VA_DISPLAY_MAGIC;
    dpy->pDriverContext = drv;
    dpy->vaIsValid = mock_dpy_valid;
    dpy->vaDestroy = mock_dpy_destroy;
    dpy->vaGetDriverNames = mock_dpy_driver_names;
    return dpy;
}

static void set_cf_int(CFMutableDictionaryRef d, CFStringRef key, int value)
{
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &value);
    assert(n != NULL);
    CFDictionarySetValue(d, key, n);
    CFRelease(n);
}

static IOSurfaceRef create_bgra_iosurface(int width, int height, uint8_t seed)
{
    CFMutableDictionaryRef props = CFDictionaryCreateMutable(
        NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    assert(props != NULL);
    set_cf_int(props, kIOSurfaceWidth, width);
    set_cf_int(props, kIOSurfaceHeight, height);
    set_cf_int(props, kIOSurfaceBytesPerElement, 4);
    set_cf_int(props, kIOSurfaceBytesPerRow, width * 4);
    set_cf_int(props, kIOSurfacePixelFormat, 0x42475241);
    IOSurfaceRef s = IOSurfaceCreate(props);
    CFRelease(props);
    assert(s != NULL);
    assert(IOSurfaceLock(s, 0, NULL) == kIOReturnSuccess);
    memset(IOSurfaceGetBaseAddress(s), seed, IOSurfaceGetAllocSize(s));
    assert(IOSurfaceUnlock(s, 0, NULL) == kIOReturnSuccess);
    return s;
}

static CVPixelBufferPoolRef create_nv12_pool(int width, int height)
{
    int fmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef wn = CFNumberCreate(NULL, kCFNumberIntType, &width);
    CFNumberRef hn = CFNumberCreate(NULL, kCFNumberIntType, &height);
    CFNumberRef fn = CFNumberCreate(NULL, kCFNumberIntType, &fmt);
    CFDictionaryRef empty = CFDictionaryCreate(
        NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *keys[] = {
        kCVPixelBufferWidthKey,
        kCVPixelBufferHeightKey,
        kCVPixelBufferPixelFormatTypeKey,
        kCVPixelBufferIOSurfacePropertiesKey,
        kCVPixelBufferMetalCompatibilityKey,
    };
    const void *vals[] = {wn, hn, fn, empty, kCFBooleanTrue};
    CFDictionaryRef attrs = CFDictionaryCreate(
        NULL, keys, vals, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferPoolRef pool = NULL;
    assert(CVPixelBufferPoolCreate(NULL, NULL, attrs, &pool) == kCVReturnSuccess);
    CFRelease(attrs);
    CFRelease(empty);
    CFRelease(fn);
    CFRelease(hn);
    CFRelease(wn);
    return pool;
}

static void create_detached_nv12_iosurfaces(CVPixelBufferPoolRef pool, IOSurfaceRef *out, int count)
{
    CVPixelBufferRef px[8];
    assert(count > 0 && count <= 8);
    /* Hold all CVPixelBuffers simultaneously during allocation so the pool
     * creates `count` distinct IOSurfaces instead of recycling slot 0. */
    for (int i = 0; i < count; ++i) {
        assert(CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &px[i]) == kCVReturnSuccess);
        assert(CVPixelBufferLockBaseAddress(px[i], 0) == kCVReturnSuccess);
        uint8_t seed = (uint8_t)(0x20 + i * 17);
        memset(CVPixelBufferGetBaseAddressOfPlane(px[i], 0), seed,
               CVPixelBufferGetBytesPerRowOfPlane(px[i], 0) * CVPixelBufferGetHeightOfPlane(px[i], 0));
        memset(CVPixelBufferGetBaseAddressOfPlane(px[i], 1), (uint8_t)(seed ^ 0x5au),
               CVPixelBufferGetBytesPerRowOfPlane(px[i], 1) * CVPixelBufferGetHeightOfPlane(px[i], 1));
        assert(CVPixelBufferUnlockBaseAddress(px[i], 0) == kCVReturnSuccess);
        out[i] = CVPixelBufferGetIOSurface(px[i]);
        assert(out[i] != NULL);
        CFRetain(out[i]);
    }
    for (int i = 0; i < count; ++i)
        CVPixelBufferRelease(px[i]);
}

static IOSurfaceRef create_detached_nv12_iosurface(CVPixelBufferPoolRef pool, uint8_t seed)
{
    (void)seed;
    IOSurfaceRef s = NULL;
    create_detached_nv12_iosurfaces(pool, &s, 1);
    return s;
}

/* Verify 40 and 80 Mbps CBR low-delay H.264 High 5.2 configuration on both
 * AVCodecContext and the VA parameter buffers delivered by h264_vaapi, plus
 * rejection of unsupported bitrates and low_power flags. */
static void test_rate_control_parameters(void)
{
    bva_encoder *bad = NULL;
    assert(bva_encoder_create(&bad, &(bva_encoder_config){
        .device = "/dev/null", .mbps = 50, .low_power = 0}) == AVERROR(EINVAL) && !bad);
    assert(bva_encoder_create(&bad, &(bva_encoder_config){
        .device = "/dev/null", .mbps = 40, .low_power = 2}) == AVERROR(EINVAL) && !bad);

    const int cases[2][2] = {{40, 0}, {80, 1}};
    CVPixelBufferPoolRef pool = create_nv12_pool(1920, 1088);
    for (int i = 0; i < 2; ++i) {
        int mbps = cases[i][0];
        int lp = cases[i][1];
        mock_va_reset();

        bva_encoder *e = NULL;
        assert(bva_encoder_create(&e, &(bva_encoder_config){
            .device = "/dev/null", .mbps = mbps, .low_power = lp, .async_depth = 1}) == 0);
        const AVCodecContext *c = bva_encoder_codec_context(e);
        assert(c != NULL);
        int64_t bps = (int64_t)mbps * 1000000;
        assert(c->width == 1920 && c->height == 1080);
        assert(c->bit_rate == bps && c->rc_min_rate == bps && c->rc_max_rate == bps);
        assert(c->rc_buffer_size == bps / 10);
        assert(c->rc_initial_buffer_occupancy == bps / 20);
        assert(c->gop_size == 600 && c->max_b_frames == 0 && c->slices == 1);
        assert(c->profile == AV_PROFILE_H264_HIGH && c->level == 52);

        /* av_hwframe_ctx_init probes vaDeriveImage without mapping pixels; no
         * frame submission may derive or map an image buffer on the CPU. */
        unsigned probes_at_open = mock_va_state.cpu_image_ops;
        IOSurfaceRef s = create_detached_nv12_iosurface(pool, (uint8_t)(0x20 + i));
        assert(IOSurfaceGetUseCount(s) == 0);
        assert(bva_encoder_submit_iosurface(e, s, NULL, NULL) == 0);
        assert(bva_encoder_flush(e) == 0);
        assert(IOSurfaceGetUseCount(s) == 0);
        CFRelease(s);

        assert(mock_va_state.last_enc_profile == VAProfileH264High);
        assert(mock_va_state.last_enc_entrypoint ==
               (lp ? VAEntrypointEncSliceLP : VAEntrypointEncSlice));
        assert(mock_va_state.last_rc_mode == VA_RC_CBR);
        assert(mock_va_state.has_rc && mock_va_state.last_rc.bits_per_second == (uint32_t)bps);
        assert(mock_va_state.has_hrd);
        assert(mock_va_state.last_hrd.buffer_size == (uint32_t)(bps / 10));
        assert(mock_va_state.last_hrd.initial_buffer_fullness == (uint32_t)(bps / 20));
        assert(mock_va_state.has_seq);
        assert(mock_va_state.last_seq.level_idc == 52);
        assert(mock_va_state.last_seq.intra_period == 600);
        assert(mock_va_state.last_seq.ip_period == 1);
        assert(mock_va_state.idr_pictures == 1);
        assert(mock_va_state.cpu_image_ops == probes_at_open);
        assert(mock_va_state.cpu_image_maps == 0);

        bva_encoder_destroy(&e);
        assert(e == NULL);
        assert(mock_va_state.active_userptr_surfaces == 0);
        /* FFmpeg 9.0 (ff_hw_base_encode_close in libavcodec/hw_base_encode.c)
         * frees every remaining pic_start entry on close, dropping recon_frames
         * and terminating VADisplay; FFmpeg 7.1 omits base_encode_pic_free on
         * close and retains the final DPB recon_image pool surface. */
#if LIBAVCODEC_VERSION_MAJOR >= 62
        assert(mock_va_state.active_pool_surfaces == 0);
        assert(mock_va_state.terminate_calls == 1);
#endif
    }
    /* When VAEntrypointEncSliceLP is absent (as on Lunar Lake Xe2 iHD), low_power=1
     * must fail without creating a stale exclusive output file so low_power=0 succeeds. */
    mock_va_reset();
    mock_va_state.disable_enc_slice_lp = 1;
    const char *tmp = getenv("TMPDIR");
    char out_tmpl[512];
    snprintf(out_tmpl, sizeof(out_tmpl), "%s/bva_lp_fallback_XXXXXX", (tmp && *tmp) ? tmp : "/tmp");
    int fd = mkstemp(out_tmpl);
    assert(fd >= 0);
    close(fd);
    assert(unlink(out_tmpl) == 0);
    bva_encoder *fb = NULL;
    assert(bva_encoder_create(&fb, &(bva_encoder_config){
        .device = "/dev/null", .output = out_tmpl, .mbps = 40, .low_power = 1, .async_depth = 1}) < 0 && !fb);
    assert(access(out_tmpl, F_OK) != 0);
    assert(bva_encoder_create(&fb, &(bva_encoder_config){
        .device = "/dev/null", .output = out_tmpl, .mbps = 40, .low_power = 0, .async_depth = 1}) == 0 && fb);
    assert(mock_va_state.last_enc_entrypoint == VAEntrypointEncSlice);
    bva_encoder_destroy(&fb);
    assert(unlink(out_tmpl) == 0);
    CVPixelBufferPoolRelease(pool);
}

/* Verify that direct NV12 IOSurface imports remain locked, use-counted, and
 * bound as VA USER_PTR surfaces while buffered inside FFmpeg's async_depth
 * FIFO after caller references are dropped, and release in exact FIFO order as
 * vaapi_encode_wait frees each input picture. */
static void test_async_iosurface_lifetime_retention(void)
{
    mock_va_reset();
    CVPixelBufferPoolRef pool = create_nv12_pool(1920, 1088);
    IOSurfaceRef s[4];
    create_detached_nv12_iosurfaces(pool, s, 4);
    CVPixelBufferPoolRelease(pool);
    for (int i = 0; i < 4; ++i)
        assert(IOSurfaceGetUseCount(s[i]) == 0);

    bva_encoder *e = NULL;
    assert(bva_encoder_create(&e, &(bva_encoder_config){
        .device = "/dev/null", .mbps = 40, .low_power = 0, .async_depth = 3}) == 0);

    bva_encoder_stats st = {0};

    /* Frame 0 enters FFmpeg's async FIFO (depth 3): no packet emitted yet, so
     * FFmpeg still holds pic[0]->input_image and s[0] stays in use. */
    assert(bva_encoder_submit_iosurface(e, s[0], NULL, NULL) == 0);
    bva_encoder_get_stats(e, &st);
    assert(st.frames == 1 && st.packets == 0 && st.imports == 1 && st.vpp_passes == 0);
    assert(IOSurfaceGetUseCount(s[0]) == 1);
    assert(mock_va_state.active_userptr_surfaces == 1);
    VASurfaceID id0 = mock_va_state.last_userptr_surface;
    uintptr_t base0 = (uintptr_t)IOSurfaceGetBaseAddress(s[0]);
    size_t yoff0 = (uintptr_t)IOSurfaceGetBaseAddressOfPlane(s[0], 0) - base0;
    size_t uvoff0 = (uintptr_t)IOSurfaceGetBaseAddressOfPlane(s[0], 1) - base0;
    assert(mock_va_state.surfaces[id0].userptr_base == base0);
    assert(mock_va_state.surfaces[id0].offsets[0] == yoff0);
    assert(mock_va_state.surfaces[id0].offsets[1] == uvoff0);

    /* Frame 1 also buffers inside the async FIFO: both s[0] and s[1] stay held. */
    assert(bva_encoder_submit_iosurface(e, s[1], NULL, NULL) == 0);
    bva_encoder_get_stats(e, &st);
    assert(st.frames == 2 && st.packets == 0 && st.imports == 2);
    assert(IOSurfaceGetUseCount(s[0]) == 1 && IOSurfaceGetUseCount(s[1]) == 1);
    assert(mock_va_state.active_userptr_surfaces == 2);

    /* Frame 2 fills async_depth=3, causing FFmpeg to sync and emit packet 0 and
     * free pic[0]->input_image: s[0] releases while s[1] and s[2] remain held. */
    assert(bva_encoder_submit_iosurface(e, s[2], NULL, NULL) == 0);
    bva_encoder_get_stats(e, &st);
    assert(st.frames == 3 && st.packets == 1 && st.imports == 3);
    assert(IOSurfaceGetUseCount(s[0]) == 0);
    assert(IOSurfaceGetUseCount(s[1]) == 1 && IOSurfaceGetUseCount(s[2]) == 1);
    assert(mock_va_state.active_userptr_surfaces == 2);

    /* Frame 3 drains packet 1: s[1] releases while s[2] and s[3] remain held. */
    assert(bva_encoder_submit_iosurface(e, s[3], NULL, NULL) == 0);
    bva_encoder_get_stats(e, &st);
    assert(st.frames == 4 && st.packets == 2 && st.imports == 4);
    assert(IOSurfaceGetUseCount(s[1]) == 0);
    assert(IOSurfaceGetUseCount(s[2]) == 1 && IOSurfaceGetUseCount(s[3]) == 1);

    /* Flush drains packets 2 and 3, releasing s[2] and s[3]. */
    assert(bva_encoder_flush(e) == 0);
    bva_encoder_get_stats(e, &st);
    assert(st.frames == 4 && st.packets == 4 && st.imports == 4);
    assert(st.cpu_copies == 0 && st.vpp_passes == 0 && st.wait_calls == 4);
    assert(IOSurfaceGetUseCount(s[2]) == 0 && IOSurfaceGetUseCount(s[3]) == 0);
    assert(mock_va_state.active_userptr_surfaces == 0);
    assert(mock_va_state.cpu_image_maps == 0);

    bva_encoder_destroy(&e);
#if LIBAVCODEC_VERSION_MAJOR >= 62
    assert(mock_va_state.active_pool_surfaces == 0);
#endif
    for (int i = 0; i < 4; ++i)
        CFRelease(s[i]);
}

/* Verify BGRA IOSurface -> GPU VPP -> h264_vaapi zero-copy conversion, forced
 * IDR cadence, and per-frame coded-buffer wait measurement (excluding probes,
 * VPP syncs, and input teardown syncs). */
static void test_bgra_vpp_zero_copy_and_wait_timing(void)
{
    mock_va_reset();
    mock_va_state.sync_delay_ns = 1500000ull; /* 1.5 ms per coded-buffer sync */

    bva_encoder *e = NULL;
    assert(bva_encoder_create(&e, &(bva_encoder_config){
        .device = "/dev/null", .mbps = 80, .low_power = 0, .async_depth = 1}) == 0);

    for (int i = 0; i < 3; ++i) {
        IOSurfaceRef bgra = create_bgra_iosurface(1920, 1080, (uint8_t)(0x40 + i));
        assert(IOSurfaceGetUseCount(bgra) == 0);
        assert(bva_encoder_submit_iosurface(e, bgra, NULL, NULL) == 0);
        /* VPP completed synchronously; only the pool NV12 hwframe stays live. */
        assert(IOSurfaceGetUseCount(bgra) == 0);
        assert(mock_va_state.active_userptr_surfaces == 0);
        CFRelease(bgra);
    }

    assert(bva_encoder_flush(e) == 0);
    bva_encoder_stats st = {0};
    bva_encoder_get_stats(e, &st);
    assert(st.frames == 3 && st.packets == 3);
    assert(st.imports == 3 && st.vpp_passes == 3 && st.cpu_copies == 0);
    assert(mock_va_state.vpp_renders == 3 && mock_va_state.cpu_image_maps == 0);
    assert(mock_va_state.has_vpp);
    assert(mock_va_state.vpp_in_std == VAProcColorStandardSRGB);
    assert(mock_va_state.vpp_out_std == VAProcColorStandardBT709);
    assert(mock_va_state.vpp_in_range == VA_SOURCE_RANGE_FULL);
    assert(mock_va_state.vpp_out_range == VA_SOURCE_RANGE_REDUCED);
    assert(mock_va_state.vpp_in_rect.width == 1920 && mock_va_state.vpp_in_rect.height == 1080);

    /* Probe calls (sync_buffer_probes >= 2) and VPP/teardown vaSyncSurface calls
     * must not pollute encoder coded-buffer wait_calls. */
    assert(mock_va_state.sync_buffer_probes >= 2);
    assert(mock_va_state.sync_surface_calls == 6); /* 3 VPP output + 3 BGRA close */
    assert(st.wait_calls == 3);
    assert(st.last_wait_ns >= 1000000ull);
    assert(st.total_wait_ns >= 3000000ull);
    assert(st.max_wait_ns >= st.last_wait_ns);

    bva_encoder_destroy(&e);
#if LIBAVCODEC_VERSION_MAJOR >= 62
    assert(mock_va_state.active_pool_surfaces == 0);
#endif
}

/* Inject both pre-queue avcodec_send_frame rejection (draining/EOF) and in-flight
 * driver encode failure (vaBeginPicture failing inside vaapi_encode_issue) and
 * verify zero leaked AVFrames, VA surfaces, or IOSurface use-counts. */
static void test_send_frame_error_cleanup(void)
{
    mock_va_reset();
    CVPixelBufferPoolRef pool = create_nv12_pool(1920, 1088);

    /* Case 1: avcodec_send_frame fails before FFmpeg references f->buf[0]
     * because the codec already entered draining state (AVERROR_EOF). */
    bva_encoder *e = NULL;
    assert(bva_encoder_create(&e, &(bva_encoder_config){
        .device = "/dev/null", .mbps = 40, .low_power = 0, .async_depth = 1}) == 0);
    IOSurfaceRef ok_surf = create_detached_nv12_iosurface(pool, 0x11);
    assert(bva_encoder_submit_iosurface(e, ok_surf, NULL, NULL) == 0);
    assert(bva_encoder_flush(e) == 0);
    assert(IOSurfaceGetUseCount(ok_surf) == 0);
    CFRelease(ok_surf);

    IOSurfaceRef eof_nv12 = create_detached_nv12_iosurface(pool, 0x22);
    assert(bva_encoder_submit_iosurface(e, eof_nv12, NULL, NULL) == AVERROR_EOF);
    /* Must release immediately before bva_encoder_destroy because FFmpeg took no ref. */
    assert(IOSurfaceGetUseCount(eof_nv12) == 0);
    assert(mock_va_state.active_userptr_surfaces == 0);
    CFRelease(eof_nv12);

    IOSurfaceRef eof_bgra = create_bgra_iosurface(1920, 1080, 0x33);
    assert(bva_encoder_submit_iosurface(e, eof_bgra, NULL, NULL) == AVERROR_EOF);
    assert(IOSurfaceGetUseCount(eof_bgra) == 0);
    assert(mock_va_state.active_userptr_surfaces == 0);
    CFRelease(eof_bgra);

    bva_encoder_stats st = {0};
    bva_encoder_get_stats(e, &st);
    assert(st.frames == 1 && st.packets == 1 && st.imports == 3 && st.cpu_copies == 0);
    bva_encoder_destroy(&e);
#if LIBAVCODEC_VERSION_MAJOR >= 62
    assert(mock_va_state.active_pool_surfaces == 0);
#endif

    /* Case 2: vaSyncBuffer times out inside avcodec_send_frame after encode_issued
     * is set; destroying the encoder discards the in-flight picture and releases
     * the imported IOSurface on both FFmpeg 7.1 and 9.0. */
    mock_va_reset();
    assert(bva_encoder_create(&e, &(bva_encoder_config){
        .device = "/dev/null", .mbps = 40, .low_power = 0, .async_depth = 1}) == 0);
    mock_va_state.fail_sync_buffer = 1;
    IOSurfaceRef failed_sync = create_detached_nv12_iosurface(pool, 0x44);
    int r = bva_encoder_submit_iosurface(e, failed_sync, NULL, NULL);
    assert(r < 0);
    mock_va_state.fail_sync_buffer = 0;
    bva_encoder_destroy(&e);
    assert(IOSurfaceGetUseCount(failed_sync) == 0);
    assert(mock_va_state.active_userptr_surfaces == 0);
    CFRelease(failed_sync);

#if LIBAVCODEC_VERSION_MAJOR >= 62
    /* Case 3 (FFmpeg 9.0+): vaBeginPicture fails inside vaapi_encode_issue
     * before encode_issued is set; ff_hw_base_encode_close frees pic_start. */
    mock_va_reset();
    assert(bva_encoder_create(&e, &(bva_encoder_config){
        .device = "/dev/null", .mbps = 40, .low_power = 0, .async_depth = 1}) == 0);
    mock_va_state.fail_encode_begin = 1;
    IOSurfaceRef failed_issue = create_detached_nv12_iosurface(pool, 0x55);
    r = bva_encoder_submit_iosurface(e, failed_issue, NULL, NULL);
    assert(r < 0);
    bva_encoder_destroy(&e);
    assert(IOSurfaceGetUseCount(failed_issue) == 0);
    assert(mock_va_state.active_userptr_surfaces == 0);
    assert(mock_va_state.active_pool_surfaces == 0);
    CFRelease(failed_issue);
#endif

    CVPixelBufferPoolRelease(pool);
}

/* Exercise bva_ffmpeg_prepare_iosurface_frame in Hecate's reusable-AVFrame
 * pattern (2732x2048 420v, single device->frame rebound every capture, async
 * encode_fifo retention, plus a rejected avcodec_send_frame cleanup). */
static void test_reusable_avframe_hecate_hook(void)
{
    mock_va_reset();
    AVBufferRef *device = NULL;
    assert(av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, "/dev/null", NULL, 0) == 0);
    AVBufferRef *frames_ref = av_hwframe_ctx_alloc(device);
    assert(frames_ref != NULL);
    AVHWFramesContext *frames = (AVHWFramesContext *)frames_ref->data;
    frames->format = AV_PIX_FMT_VAAPI;
    frames->sw_format = AV_PIX_FMT_NV12;
    frames->width = 2732;
    frames->height = 2048;
    frames->initial_pool_size = 0;
    assert(av_hwframe_ctx_init(frames_ref) == 0);

    const AVCodec *codec = avcodec_find_encoder_by_name("h264_vaapi");
    assert(codec != NULL);
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    assert(ctx != NULL);
    ctx->width = 2732;
    ctx->height = 2048;
    ctx->pix_fmt = AV_PIX_FMT_VAAPI;
    ctx->time_base = (AVRational){1, 60};
    ctx->framerate = (AVRational){60, 1};
    ctx->bit_rate = ctx->rc_max_rate = 80000000;
    ctx->rc_buffer_size = 80000000 / 60;
    ctx->gop_size = 600;
    ctx->max_b_frames = 0;
    ctx->profile = AV_PROFILE_H264_HIGH;
    ctx->slices = 1;
    ctx->hw_frames_ctx = av_buffer_ref(frames_ref);
    assert(ctx->hw_frames_ctx != NULL);
    assert(av_opt_set(ctx->priv_data, "rc_mode", "CBR", 0) == 0);
    assert(av_opt_set_int(ctx->priv_data, "async_depth", 2, 0) == 0);
    assert(avcodec_open2(ctx, codec, NULL) == 0);

    CVPixelBufferPoolRef pool = create_nv12_pool(2732, 2048);
    IOSurfaceRef s[3];
    create_detached_nv12_iosurfaces(pool, s, 3);
    CVPixelBufferPoolRelease(pool);

    AVFrame *reused = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    assert(reused && pkt);
    unsigned imports = 0, vpp = 0, packets = 0;

    for (int i = 0; i < 2; ++i) {
        assert(bva_ffmpeg_prepare_iosurface_frame(
            reused, frames_ref, VA_INVALID_ID, 2732, 2048,
            s[i], NULL, NULL, &imports, &vpp) == 0);
        reused->pts = i;
        assert(avcodec_send_frame(ctx, reused) == 0);
        while (avcodec_receive_packet(ctx, pkt) == 0) {
            ++packets;
            av_packet_unref(pkt);
        }
    }
    /* Rebinding `reused` dropped the device's ref on s[0], and packet 0 drained
     * on i=1, so s[0] is completely released while s[1] stays held by both
     * `reused` and FFmpeg's async FIFO! */
    assert(packets == 1 && imports == 2 && vpp == 0);
    assert(IOSurfaceGetUseCount(s[0]) == 0);
    assert(IOSurfaceGetUseCount(s[1]) == 1);

    /* Drain encoder, then test failed avcodec_send_frame on `reused` with s[2]:
     * unreffing `reused` releases s[2] cleanly with zero leaks. */
    assert(avcodec_send_frame(ctx, NULL) == 0);
    while (avcodec_receive_packet(ctx, pkt) == 0) {
        ++packets;
        av_packet_unref(pkt);
    }
    /* `reused` still holds its own ref to s[1] until rebound to s[2]! */
    assert(IOSurfaceGetUseCount(s[1]) == 1);
    assert(bva_ffmpeg_prepare_iosurface_frame(
        reused, frames_ref, VA_INVALID_ID, 2732, 2048,
        s[2], NULL, NULL, &imports, &vpp) == 0);
    assert(IOSurfaceGetUseCount(s[1]) == 0);
    assert(IOSurfaceGetUseCount(s[2]) == 1);
    assert(avcodec_send_frame(ctx, reused) == AVERROR_EOF);
    av_frame_free(&reused);
    assert(IOSurfaceGetUseCount(s[2]) == 0);

    assert(packets == 2 && imports == 3 && vpp == 0 && mock_va_state.cpu_image_maps == 0);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    av_buffer_unref(&frames_ref);
    av_buffer_unref(&device);
    assert(mock_va_state.active_userptr_surfaces == 0);
#if LIBAVCODEC_VERSION_MAJOR >= 62
    assert(mock_va_state.active_pool_surfaces == 0);
#endif
    for (int i = 0; i < 3; ++i)
        CFRelease(s[i]);
}

static void noop_src(void *p) { (void)p; }
static int ready_src(void *p) { (void)p; return 0; }
static unsigned layout_reads;
static int describe_layout_src(void *p, bva_layout *out)
{
    ++layout_reads;
    *out = *(const bva_layout *)p;
    return 0;
}
static const bva_source_ops layout_ops = {
    noop_src, ready_src, ready_src, describe_layout_src, noop_src, noop_src
};

/* Exercise an explicit +64 byte sub-row offset on a real 420v IOSurface. */
static void test_iosurface_subrow_offset(void)
{
    mock_va_reset();
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t ysize = 1920 * 1088;
    size_t raw = 64 + ysize * 3 / 2;
    size_t alloc = ((raw + page - 1) / page) * page;

    CFMutableDictionaryRef props = CFDictionaryCreateMutable(
        NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef yp = CFDictionaryCreateMutable(
        NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef uvp = CFDictionaryCreateMutable(
        NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    assert(props && yp && uvp);
    set_cf_int(props, kIOSurfaceWidth, 1920);
    set_cf_int(props, kIOSurfaceHeight, 1088);
    set_cf_int(props, kIOSurfacePixelFormat, 0x34323076);
    set_cf_int(props, kIOSurfaceAllocSize, (int)alloc);
    set_cf_int(yp, kIOSurfacePlaneWidth, 1920);
    set_cf_int(yp, kIOSurfacePlaneHeight, 1088);
    set_cf_int(yp, kIOSurfacePlaneBytesPerElement, 1);
    set_cf_int(yp, kIOSurfacePlaneBytesPerRow, 1920);
    set_cf_int(yp, kIOSurfacePlaneOffset, 64);
    set_cf_int(yp, kIOSurfacePlaneSize, (int)ysize);
    set_cf_int(uvp, kIOSurfacePlaneWidth, 960);
    set_cf_int(uvp, kIOSurfacePlaneHeight, 544);
    set_cf_int(uvp, kIOSurfacePlaneBytesPerElement, 2);
    set_cf_int(uvp, kIOSurfacePlaneBytesPerRow, 1920);
    set_cf_int(uvp, kIOSurfacePlaneOffset, (int)(64 + ysize));
    set_cf_int(uvp, kIOSurfacePlaneSize, (int)(ysize / 2));
    const void *planes[2] = {yp, uvp};
    CFArrayRef arr = CFArrayCreate(NULL, planes, 2, &kCFTypeArrayCallBacks);
    CFDictionarySetValue(props, kIOSurfacePlaneInfo, arr);
    IOSurfaceRef surf64 = IOSurfaceCreate(props);
    CFRelease(arr);
    CFRelease(uvp);
    CFRelease(yp);
    CFRelease(props);
    assert(surf64 != NULL);

    bva_encoder *e = NULL;
    assert(bva_encoder_create(&e, &(bva_encoder_config){
        .device = "/dev/null", .mbps = 40, .low_power = 0, .async_depth = 1}) == 0);
    assert(bva_encoder_submit_iosurface(e, surf64, NULL, NULL) == 0);
    VASurfaceID sid = mock_va_state.last_userptr_surface;
    assert(mock_va_state.surfaces[sid].offsets[0] == 64);
    assert(mock_va_state.surfaces[sid].offsets[1] == 64 + ysize);
    assert(mock_va_state.surfaces[sid].pitches[0] == IOSurfaceGetBytesPerRowOfPlane(surf64, 0));
    assert(mock_va_state.surfaces[sid].pitches[1] == IOSurfaceGetBytesPerRowOfPlane(surf64, 1));
    assert(mock_va_state.cpu_image_maps == 0);
    assert(bva_encoder_flush(e) == 0);
    bva_encoder_destroy(&e);
    assert(IOSurfaceGetUseCount(surf64) == 0);
    CFRelease(surf64);
}

/* Page-backed input exercises both import callers without a CoreVideo pool.
 * The copied submission also checks that the VA double observes CPU uploads. */
static void test_userptr_layout_and_copy_detector(void)
{
    mock_va_reset();
    bva_encoder *e = NULL;
    assert(bva_encoder_create(&e, &(bva_encoder_config){
        .device = "/dev/null", .mbps = 40, .low_power = 0, .async_depth = 2}) == 0);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t ysize = 1920 * 1088;
    size_t raw = 64 + ysize * 3 / 2;
    size_t alloc = ((raw + page - 1) / page) * page;
    void *mem = NULL;
    assert(posix_memalign(&mem, page, alloc) == 0);
    memset(mem, 0x80, alloc);
    bva_layout layout = {
        .base = (uintptr_t)mem,
        .size = alloc,
        .page_size = page,
        .fourcc = VA_FOURCC_NV12,
        .width = 1920,
        .height = 1088,
        .planes = 2,
        .pitch = {1920, 1920},
        .offset = {64, 64 + ysize},
    };
    /* Both encoder entry points select their frame format from the same
     * descriptor VA imported while the producer was locked. */
    layout_reads = 0;
    assert(bva_encoder_submit_source(e, &layout_ops, &layout) == 0);
    assert(layout_reads == 1);
    VASurfaceID sid = mock_va_state.last_userptr_surface;
    assert(mock_va_state.active_userptr_surfaces == 1);
    assert(mock_va_state.surfaces[sid].userptr_base == (uintptr_t)mem);
    assert(mock_va_state.surfaces[sid].offsets[0] == 64);
    assert(mock_va_state.surfaces[sid].offsets[1] == 64 + ysize);
    assert(bva_encoder_submit_nv12(e, &layout_ops, &layout, 0) == 0);
    assert(layout_reads == 2);
    assert(mock_va_state.cpu_image_maps == 0);
    assert(bva_encoder_submit_nv12(e, &layout_ops, &layout, 1) == 0);
    assert(mock_va_state.cpu_image_maps == 1);

    assert(bva_encoder_flush(e) == 0);
    bva_encoder_stats st = {0};
    bva_encoder_get_stats(e, &st);
    assert(st.frames == 3 && st.packets == 3 && st.imports == 2 && st.cpu_copies == 1);
    bva_encoder_destroy(&e);
    assert(mock_va_state.active_userptr_surfaces == 0);
    free(mem);
}

int main(int argc, char **argv)
{
    assert(setenv("LIBVA_DRIVER_NAME", "mock", 1) == 0);
    test_userptr_layout_and_copy_detector();
    if (argc == 2 && !strcmp(argv[1], "--userptr")) {
        puts("FfmpegPipelineTests: user-pointer descriptor, asynchronous import and upload control passed");
        return 0;
    }
    test_rate_control_parameters();
    test_async_iosurface_lifetime_retention();
    test_bgra_vpp_zero_copy_and_wait_timing();
    test_send_frame_error_cleanup();
    test_reusable_avframe_hecate_hook();
    test_iosurface_subrow_offset();
    puts("FfmpegPipelineTests: 40/80 Mbps config, async AVBufferRef retention, zero CPU copies, wait timing, Hecate hook, and send_frame error cleanup passed");
    return 0;
}
