/* SPDX-License-Identifier: MIT */
/* FFmpeg VA-API H.264 zero-copy input and session pipeline (#781, #461).
 * Shares one VADisplay across USER_PTR surface import, optional GPU VPP color/
 * padding conversion, and libavcodec h264_vaapi encoding, while timing the VA
 * driver's coded-buffer completion waits per emitted packet.
 */
#include "bva_ffmpeg.h"
#include <errno.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/opt.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <va/va_backend.h>
#include <va/va_vpp.h>

#define BVA_WAIT_FIFO_CAP 64
#define BVA_MAX_SYNC_SLOTS 8

struct bva_encoder {
    AVBufferRef *device, *frames;
    AVCodecContext *codec;
    VADisplay display;
    VAConfigID config;
    VAContextID context;
    FILE *output;
    bva_encoder_stats stats;
    uint64_t wait_fifo[BVA_WAIT_FIFO_CAP];
    unsigned wait_head, wait_count;
    int in_encode_call;
    int sync_slot;
};

/* Heap-allocated AVBufferRef payload for direct NV12 imports.
 * Keeping an AVHWDeviceContext reference until after bva_input_close finishes
 * guarantees vaSyncSurface and vaDestroySurfaces execute before vaTerminate
 * even if an external AVFrame outlives bva_encoder_destroy; in av_frame_unref
 * (libavutil/frame.c, FFmpeg 7.1/9.0) buf[] entries release before hw_frames_ctx.
 */
typedef struct {
    bva_input input;
    AVBufferRef *device;
#ifdef __APPLE__
    bva_iosurface iosurface;
#endif
} bva_owned_source;

typedef struct {
    VADriverContextP drv;
    bva_encoder *enc;
    VAStatus (*orig_sync_buffer)(VADriverContextP, VABufferID, uint64_t);
    VAStatus (*orig_sync_surface)(VADriverContextP, VASurfaceID);
    int use_surface_sync;
} bva_sync_slot;

static pthread_mutex_t sync_mu = PTHREAD_MUTEX_INITIALIZER;
static bva_sync_slot sync_slots[BVA_MAX_SYNC_SLOTS];
static _Thread_local int in_input_teardown;

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void record_encoder_wait(bva_encoder *e, uint64_t elapsed)
{
    ++e->stats.wait_calls;
    e->stats.last_wait_ns = elapsed;
    e->stats.total_wait_ns += elapsed;
    if (elapsed > e->stats.max_wait_ns)
        e->stats.max_wait_ns = elapsed;
    if (e->wait_count < BVA_WAIT_FIFO_CAP) {
        unsigned idx = (e->wait_head + e->wait_count) % BVA_WAIT_FIFO_CAP;
        e->wait_fifo[idx] = elapsed;
        ++e->wait_count;
    }
}

static uint64_t pop_encoder_wait(bva_encoder *e)
{
    if (!e->wait_count)
        return 0;
    uint64_t w = e->wait_fifo[e->wait_head];
    e->wait_head = (e->wait_head + 1) % BVA_WAIT_FIFO_CAP;
    --e->wait_count;
    return w;
}

static VAStatus wrapped_sync_buffer(VADriverContextP ctx, VABufferID buf, uint64_t timeout_ns)
{
    VAStatus (*orig)(VADriverContextP, VABufferID, uint64_t) = NULL;
    bva_encoder *enc = NULL;
    pthread_mutex_lock(&sync_mu);
    for (int i = 0; i < BVA_MAX_SYNC_SLOTS; ++i) {
        if (sync_slots[i].drv == ctx) {
            orig = sync_slots[i].orig_sync_buffer;
            enc = sync_slots[i].enc;
            break;
        }
    }
    pthread_mutex_unlock(&sync_mu);
    if (!orig)
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    uint64_t t0 = monotonic_ns();
    VAStatus status = orig(ctx, buf, timeout_ns);
    uint64_t elapsed = monotonic_ns() - t0;
    if (enc && enc->in_encode_call && !in_input_teardown &&
        buf != VA_INVALID_ID && status == VA_STATUS_SUCCESS) {
        record_encoder_wait(enc, elapsed);
    }
    return status;
}

static VAStatus wrapped_sync_surface(VADriverContextP ctx, VASurfaceID surface)
{
    VAStatus (*orig)(VADriverContextP, VASurfaceID) = NULL;
    bva_encoder *enc = NULL;
    int count_wait = 0;
    pthread_mutex_lock(&sync_mu);
    for (int i = 0; i < BVA_MAX_SYNC_SLOTS; ++i) {
        if (sync_slots[i].drv == ctx) {
            orig = sync_slots[i].orig_sync_surface;
            enc = sync_slots[i].enc;
            count_wait = sync_slots[i].use_surface_sync;
            break;
        }
    }
    pthread_mutex_unlock(&sync_mu);
    if (!orig)
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    uint64_t t0 = monotonic_ns();
    VAStatus status = orig(ctx, surface);
    uint64_t elapsed = monotonic_ns() - t0;
    if (count_wait && enc && enc->in_encode_call && !in_input_teardown &&
        surface != VA_INVALID_SURFACE && status == VA_STATUS_SUCCESS) {
        record_encoder_wait(enc, elapsed);
    }
    return status;
}

static int install_sync_hook(bva_encoder *e)
{
    VADisplayContextP dpy = (VADisplayContextP)e->display;
    if (!dpy || !dpy->pDriverContext || !dpy->pDriverContext->vtable)
        return -1;
    VADriverContextP drv = dpy->pDriverContext;
    struct VADriverVTable *vt = drv->vtable;
    int slot = -1;
    pthread_mutex_lock(&sync_mu);
    for (int i = 0; i < BVA_MAX_SYNC_SLOTS; ++i) {
        if (!sync_slots[i].drv) {
            slot = i;
            break;
        }
    }
    if (slot >= 0) {
        /* ff_vaapi_encode_init (libavcodec/vaapi_encode.c) already probed
         * vaSyncBuffer(VA_INVALID_ID) during avcodec_open2; fall back to timing
         * vaSyncSurface only when the driver lacks vaSyncBuffer. */
        int has_sync_buf = vt->vaSyncBuffer != NULL &&
            vt->vaSyncBuffer(drv, VA_INVALID_ID, 0) != VA_STATUS_ERROR_UNIMPLEMENTED;
        sync_slots[slot].drv = drv;
        sync_slots[slot].enc = e;
        sync_slots[slot].orig_sync_buffer = vt->vaSyncBuffer;
        sync_slots[slot].orig_sync_surface = vt->vaSyncSurface;
        sync_slots[slot].use_surface_sync = !has_sync_buf;
        if (vt->vaSyncBuffer)
            vt->vaSyncBuffer = wrapped_sync_buffer;
        if (vt->vaSyncSurface && !has_sync_buf)
            vt->vaSyncSurface = wrapped_sync_surface;
    }
    pthread_mutex_unlock(&sync_mu);
    e->sync_slot = slot;
    return slot >= 0 ? 0 : -1;
}

static void remove_sync_hook(bva_encoder *e)
{
    if (e->sync_slot < 0)
        return;
    pthread_mutex_lock(&sync_mu);
    bva_sync_slot *s = &sync_slots[e->sync_slot];
    if (s->drv && s->drv->vtable) {
        s->drv->vtable->vaSyncBuffer = s->orig_sync_buffer;
        if (s->use_surface_sync)
            s->drv->vtable->vaSyncSurface = s->orig_sync_surface;
    }
    memset(s, 0, sizeof(*s));
    pthread_mutex_unlock(&sync_mu);
    e->sync_slot = -1;
}

static void release_owned_source(void *opaque, uint8_t *data)
{
    (void)opaque;
    bva_owned_source *owned = (bva_owned_source *)data;
    ++in_input_teardown;
    bva_result r = bva_input_close(&owned->input);
    --in_input_teardown;
    if (r != BVA_OK) {
        fputs("#781 input cleanup failed; retaining GPU ownership until process exit\n", stderr);
        abort();
    }
    av_buffer_unref(&owned->device);
    free(owned);
}

static int map_bva_error(bva_result r)
{
    if (r == BVA_NEEDS_ALIAS)
        return AVERROR(ENOTSUP);
    if (r == BVA_BAD_LAYOUT)
        return AVERROR(EINVAL);
    return AVERROR(EIO);
}

#ifdef __APPLE__
static int producer_already_complete(void *unused)
{
    (void)unused;
    return 0;
}
#endif

static int open_owned_source(bva_owned_source **out, AVBufferRef *device_ref,
                             VADisplay display, const bva_source_ops *ops, void *source)
{
    bva_owned_source *owned = calloc(1, sizeof(*owned));
    if (!owned)
        return AVERROR(ENOMEM);
    void *bound_source = source;
#ifdef __APPLE__
    if (ops == &bva_iosurface_ops) {
        if (!source) {
            free(owned);
            return AVERROR(EINVAL);
        }
        owned->iosurface = *(const bva_iosurface *)source;
        if (!owned->iosurface.wait_producer)
            owned->iosurface.wait_producer = producer_already_complete;
        bound_source = &owned->iosurface;
    }
#endif
    bva_result r = bva_input_open(&owned->input, display, ops, bound_source);
    if (r != BVA_OK) {
        if (r == BVA_NEEDS_ALIAS)
            fputs("#781 input needs GPU alias (#777); no CPU fallback\n", stderr);
        free(owned);
        return map_bva_error(r);
    }
    owned->device = av_buffer_ref(device_ref);
    if (!owned->device) {
        ++in_input_teardown;
        bva_result cr = bva_input_close(&owned->input);
        --in_input_teardown;
        if (cr != BVA_OK)
            abort();
        free(owned);
        return AVERROR(ENOMEM);
    }
    *out = owned;
    return 0;
}

int bva_ffmpeg_prepare_source_frame(AVFrame *frame, AVBufferRef *hw_frames_ctx,
                                    VAContextID vpp_context, int visible_width,
                                    int visible_height, const bva_source_ops *ops,
                                    void *source, unsigned *imports_out,
                                    unsigned *vpp_passes_out)
{
    if (!frame || !hw_frames_ctx || !ops || visible_width <= 0 || visible_height <= 0 ||
        visible_width > UINT16_MAX || visible_height > UINT16_MAX)
        return AVERROR(EINVAL);
    av_frame_unref(frame);

    AVHWFramesContext *frames = (AVHWFramesContext *)hw_frames_ctx->data;
    if (!frames || !frames->device_ctx || !frames->device_ref ||
        frames->format != AV_PIX_FMT_VAAPI || frames->sw_format != AV_PIX_FMT_NV12 ||
        frames->width < visible_width || frames->height < visible_height)
        return AVERROR(EINVAL);
    VADisplay display = ((AVVAAPIDeviceContext *)frames->device_ctx->hwctx)->display;

    bva_owned_source *owned = NULL;
    int err = open_owned_source(&owned, frames->device_ref, display, ops, source);
    if (err < 0)
        return err;
    if (imports_out)
        ++*imports_out;

    const bva_layout *layout = &owned->input.layout;

    /* Direct zero-VPP path: NV12 backing matches the encoder's macroblock-
     * aligned surface context (e.g. 1920x1088 for 1080p or 2732x2048). */
    if (layout->fourcc == VA_FOURCC_NV12 &&
        layout->width == (uint32_t)frames->width && layout->height == (uint32_t)frames->height) {
        AVBufferRef *owner_ref = av_buffer_create((uint8_t *)owned, sizeof(*owned),
                                                  release_owned_source, NULL, 0);
        if (!owner_ref) {
            release_owned_source(NULL, (uint8_t *)owned);
            return AVERROR(ENOMEM);
        }
        VASurfaceID surface_id = owned->input.surface;
        frame->hw_frames_ctx = av_buffer_ref(hw_frames_ctx);
        if (!frame->hw_frames_ctx) {
            av_buffer_unref(&owner_ref);
            return AVERROR(ENOMEM);
        }
        frame->format = AV_PIX_FMT_VAAPI;
        frame->width = visible_width;
        frame->height = visible_height;
        frame->buf[0] = owner_ref;
        frame->data[3] = (uint8_t *)(uintptr_t)surface_id;
        return 0;
    }

    /* GPU VPP path: BGRA (sRGB full-range -> BT.709 limited-range NV12) or
     * unpadded NV12 (e.g. 1920x1080 -> 1920x1088 NV12) without CPU copies. */
    if ((layout->fourcc != VA_FOURCC_BGRA && layout->fourcc != VA_FOURCC_NV12) ||
        layout->width < (uint32_t)visible_width || layout->height < (uint32_t)visible_height ||
        vpp_context == VA_INVALID_ID) {
        release_owned_source(NULL, (uint8_t *)owned);
        return AVERROR(EINVAL);
    }

    err = av_hwframe_get_buffer(hw_frames_ctx, frame, 0);
    if (err < 0) {
        release_owned_source(NULL, (uint8_t *)owned);
        return err;
    }

    VASurfaceID output = (VASurfaceID)(uintptr_t)frame->data[3];
    VARectangle rect = {0, 0, (uint16_t)visible_width, (uint16_t)visible_height};
    VAProcPipelineParameterBuffer p = {0};
    p.surface = owned->input.surface;
    p.surface_region = &rect;
    p.output_region = &rect;
    if (layout->fourcc == VA_FOURCC_BGRA) {
        p.surface_color_standard = VAProcColorStandardSRGB;
        p.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
    } else {
        p.surface_color_standard = VAProcColorStandardBT709;
        p.input_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
    }
    p.output_color_standard = VAProcColorStandardBT709;
    p.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;

    VABufferID buffer = VA_INVALID_ID;
    VAStatus vas = vaCreateBuffer(display, vpp_context, VAProcPipelineParameterBufferType,
                                  sizeof(p), 1, &p, &buffer);
    int begun = 0;
    if (vas == VA_STATUS_SUCCESS) {
        vas = vaBeginPicture(display, vpp_context, output);
        begun = (vas == VA_STATUS_SUCCESS);
    }
    if (vas == VA_STATUS_SUCCESS)
        vas = vaRenderPicture(display, vpp_context, &buffer, 1);
    if (begun) {
        VAStatus end_s = vaEndPicture(display, vpp_context);
        if (vas == VA_STATUS_SUCCESS)
            vas = end_s;
    }
    if (vas == VA_STATUS_SUCCESS)
        vas = vaSyncSurface(display, output);
    if (buffer != VA_INVALID_ID)
        vaDestroyBuffer(display, buffer);

    /* VPP completed on `output`; release the temporary USER_PTR source import
     * now so H.264 reference pictures retain only the pool NV12 hwframe. */
    release_owned_source(NULL, (uint8_t *)owned);
    if (vas != VA_STATUS_SUCCESS) {
        av_frame_unref(frame);
        return AVERROR(EIO);
    }
    frame->width = visible_width;
    frame->height = visible_height;
    if (vpp_passes_out)
        ++*vpp_passes_out;
    return 0;
}

#ifdef __APPLE__
int bva_ffmpeg_prepare_iosurface_frame(AVFrame *frame, AVBufferRef *hw_frames_ctx,
                                       VAContextID vpp_context, int visible_width,
                                       int visible_height, IOSurfaceRef surface,
                                       int (*wait_producer)(void *), void *producer,
                                       unsigned *imports_out, unsigned *vpp_passes_out)
{
    if (!surface)
        return AVERROR(EINVAL);
    bva_iosurface src = {
        .surface = surface,
        .wait_producer = wait_producer ? wait_producer : producer_already_complete,
        .producer = producer,
    };
    return bva_ffmpeg_prepare_source_frame(frame, hw_frames_ctx, vpp_context,
                                           visible_width, visible_height,
                                           &bva_iosurface_ops, &src,
                                           imports_out, vpp_passes_out);
}
#endif

static int drain_packets(bva_encoder *e)
{
    AVPacket *p = av_packet_alloc();
    if (!p)
        return AVERROR(ENOMEM);
    int err = 0;
    for (;;) {
        e->in_encode_call = 1;
        int r = avcodec_receive_packet(e->codec, p);
        e->in_encode_call = 0;
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF)
            break;
        if (r < 0) {
            err = r;
            break;
        }
        uint64_t wait_ns = pop_encoder_wait(e);
        e->stats.last_wait_ns = wait_ns;
        ++e->stats.packets;
        if (e->output && fwrite(p->data, 1, (size_t)p->size, e->output) != (size_t)p->size) {
            av_packet_unref(p);
            err = AVERROR(EIO);
            break;
        }
        fprintf(stderr, "#781 packet pts=%lld bytes=%d wait_ns=%llu\n",
                (long long)p->pts, p->size, (unsigned long long)wait_ns);
        av_packet_unref(p);
    }
    av_packet_free(&p);
    return err;
}

static int submit_frame(bva_encoder *e, AVFrame *f)
{
    f->width = e->codec->width;
    f->height = e->codec->height;
    f->pts = e->stats.frames;
    f->color_range = AVCOL_RANGE_MPEG;
    f->colorspace = AVCOL_SPC_BT709;
    f->color_primaries = AVCOL_PRI_BT709;
    f->color_trc = AVCOL_TRC_BT709;
    if (e->stats.frames % 600 == 0 || e->stats.frames == 150)
        f->pict_type = AV_PICTURE_TYPE_I;

    e->in_encode_call = 1;
    int r = avcodec_send_frame(e->codec, f);
    e->in_encode_call = 0;
    /* Always drop our local reference: if avcodec_send_frame failed before
     * queuing `f` (libavcodec/encode.c), this immediately releases the imported
     * VA surface and IOSurface lock; otherwise FFmpeg owns its picture ref. */
    av_frame_free(&f);
    if (r < 0)
        return r;
    ++e->stats.frames;
    return drain_packets(e);
}

int bva_encoder_create(bva_encoder **out, const bva_encoder_config *cfg)
{
    if (!out)
        return AVERROR(EINVAL);
    *out = NULL;
    if (!cfg || !cfg->device || (cfg->mbps != 40 && cfg->mbps != 80) ||
        (cfg->low_power != 0 && cfg->low_power != 1))
        return AVERROR(EINVAL);

    int async_depth = cfg->async_depth > 0 ? cfg->async_depth : 1;
    bva_encoder *e = calloc(1, sizeof(*e));
    if (!e)
        return AVERROR(ENOMEM);
    e->config = VA_INVALID_ID;
    e->context = VA_INVALID_ID;
    e->sync_slot = -1;

    int err = 0;

    err = av_hwdevice_ctx_create(&e->device, AV_HWDEVICE_TYPE_VAAPI, cfg->device, NULL, 0);
    if (err < 0)
        goto fail;
    AVHWDeviceContext *dev = (AVHWDeviceContext *)e->device->data;
    e->display = ((AVVAAPIDeviceContext *)dev->hwctx)->display;

    e->frames = av_hwframe_ctx_alloc(e->device);
    if (!e->frames) {
        err = AVERROR(ENOMEM);
        goto fail;
    }
    AVHWFramesContext *frames = (AVHWFramesContext *)e->frames->data;
    frames->format = AV_PIX_FMT_VAAPI;
    frames->sw_format = AV_PIX_FMT_NV12;
    frames->width = 1920;
    frames->height = 1088;
    frames->initial_pool_size = 0;
    err = av_hwframe_ctx_init(e->frames);
    if (err < 0)
        goto fail;

    const AVCodec *codec = avcodec_find_encoder_by_name("h264_vaapi");
    if (!codec) {
        err = AVERROR_ENCODER_NOT_FOUND;
        goto fail;
    }
    e->codec = avcodec_alloc_context3(codec);
    if (!e->codec) {
        err = AVERROR(ENOMEM);
        goto fail;
    }

    AVCodecContext *c = e->codec;
    c->width = 1920;
    c->height = 1080;
    c->pix_fmt = AV_PIX_FMT_VAAPI;
    c->time_base = (AVRational){1, 60};
    c->framerate = (AVRational){60, 1};
    c->bit_rate = c->rc_min_rate = c->rc_max_rate = (int64_t)cfg->mbps * 1000000;
    c->rc_buffer_size = (int)(c->bit_rate / 10);
    c->rc_initial_buffer_occupancy = c->rc_buffer_size / 2;
    c->gop_size = 600;
    c->max_b_frames = 0;
    c->profile = AV_PROFILE_H264_HIGH;
    c->level = 52;
    c->qmin = 1;
    c->qmax = 51;
    c->slices = 1;
    c->color_range = AVCOL_RANGE_MPEG;
    c->colorspace = AVCOL_SPC_BT709;
    c->color_primaries = AVCOL_PRI_BT709;
    c->color_trc = AVCOL_TRC_BT709;
    c->hw_frames_ctx = av_buffer_ref(e->frames);
    if (!c->hw_frames_ctx) {
        err = AVERROR(ENOMEM);
        goto fail;
    }
    if ((err = av_opt_set(c->priv_data, "rc_mode", "CBR", 0)) < 0 ||
        (err = av_opt_set_int(c->priv_data, "low_power", cfg->low_power, 0)) < 0 ||
        (err = av_opt_set_int(c->priv_data, "async_depth", async_depth, 0)) < 0 ||
        (err = av_opt_set_int(c->priv_data, "idr_interval", 0, 0)) < 0 ||
        (err = avcodec_open2(c, codec, NULL)) < 0)
        goto fail;

    if (vaCreateConfig(e->display, VAProfileNone, VAEntrypointVideoProc,
                       NULL, 0, &e->config) != VA_STATUS_SUCCESS ||
        vaCreateContext(e->display, e->config, 1920, 1088, VA_PROGRESSIVE,
                        NULL, 0, &e->context) != VA_STATUS_SUCCESS) {
        err = AVERROR(EIO);
        goto fail;
    }
    if (install_sync_hook(e) != 0) {
        err = AVERROR(ENOMEM);
        goto fail;
    }
    /* Open exclusive output only after codec/VA setup so failed attempts (such
     * as a low-power probe before fallback) do not leave an empty file. */
    if (cfg->output) {
        e->output = fopen(cfg->output, "wbx");
        if (!e->output) {
            err = errno ? AVERROR(errno) : AVERROR(EIO);
            goto fail;
        }
    }

    *out = e;
    return 0;

fail:
    bva_encoder_destroy(&e);
    return err;
}

int bva_encoder_submit_source(bva_encoder *e, const bva_source_ops *ops, void *source)
{
    if (!e || !ops)
        return AVERROR(EINVAL);
    AVFrame *f = av_frame_alloc();
    if (!f)
        return AVERROR(ENOMEM);
    unsigned before_imports = e->stats.imports;
    int err = bva_ffmpeg_prepare_source_frame(f, e->frames, e->context,
                                              e->codec->width, e->codec->height,
                                              ops, source, &e->stats.imports,
                                              &e->stats.vpp_passes);
    if (err < 0) {
        av_frame_free(&f);
        return err;
    }
    if (e->stats.imports != before_imports) {
        VASurfaceID sid = (VASurfaceID)(uintptr_t)f->data[3];
        fprintf(stderr, "#781 import pts=%u surface=%u imports_total=%u\n",
                e->stats.frames, sid, e->stats.imports);
    }
    return submit_frame(e, f);
}

#ifdef __APPLE__
int bva_encoder_submit_iosurface(bva_encoder *e, IOSurfaceRef surface,
                                 int (*wait_producer)(void *), void *producer)
{
    if (!e || !surface)
        return AVERROR(EINVAL);
    bva_iosurface src = {
        .surface = surface,
        .wait_producer = wait_producer ? wait_producer : producer_already_complete,
        .producer = producer,
    };
    return bva_encoder_submit_source(e, &bva_iosurface_ops, &src);
}
#endif

int bva_encoder_submit_nv12(bva_encoder *e, const bva_source_ops *ops, void *source, int copied)
{
    if (!e || !ops)
        return AVERROR(EINVAL);
    if (!copied) {
        bva_owned_source *owned = NULL;
        AVHWFramesContext *frames = (AVHWFramesContext *)e->frames->data;
        int err = open_owned_source(&owned, frames->device_ref, e->display, ops, source);
        if (err < 0)
            return err;
        ++e->stats.imports;
        fprintf(stderr, "#781 import pts=%u surface=%u imports_total=%u\n",
                e->stats.frames, owned->input.surface, e->stats.imports);

        const bva_layout *layout = &owned->input.layout;
        if (layout->fourcc != VA_FOURCC_NV12 || layout->width != 1920 || layout->height != 1088) {
            release_owned_source(NULL, (uint8_t *)owned);
            return AVERROR(EINVAL);
        }

        AVFrame *f = av_frame_alloc();
        if (!f) {
            release_owned_source(NULL, (uint8_t *)owned);
            return AVERROR(ENOMEM);
        }
        AVBufferRef *owner_ref = av_buffer_create((uint8_t *)owned, sizeof(*owned),
                                                  release_owned_source, NULL, 0);
        if (!owner_ref) {
            release_owned_source(NULL, (uint8_t *)owned);
            av_frame_free(&f);
            return AVERROR(ENOMEM);
        }
        VASurfaceID sid = owned->input.surface;
        f->hw_frames_ctx = av_buffer_ref(e->frames);
        if (!f->hw_frames_ctx) {
            av_buffer_unref(&owner_ref);
            av_frame_free(&f);
            return AVERROR(ENOMEM);
        }
        f->format = AV_PIX_FMT_VAAPI;
        f->width = 1920;
        f->height = 1088;
        f->buf[0] = owner_ref;
        f->data[3] = (uint8_t *)(uintptr_t)sid;
        return submit_frame(e, f);
    }

    ops->retain(source);
    if (ops->wait(source) || ops->lock(source)) {
        ops->release(source);
        return AVERROR(EIO);
    }
    bva_layout l = {0};
    if (ops->describe(source, &l) || l.fourcc != VA_FOURCC_NV12 ||
        l.width != 1920 || l.height != 1088) {
        ops->unlock(source);
        ops->release(source);
        return AVERROR(EINVAL);
    }
    AVFrame *f = av_frame_alloc();
    AVFrame *sw = av_frame_alloc();
    if (!f || !sw) {
        av_frame_free(&f);
        av_frame_free(&sw);
        ops->unlock(source);
        ops->release(source);
        return AVERROR(ENOMEM);
    }
    sw->format = AV_PIX_FMT_NV12;
    sw->width = 1920;
    sw->height = 1088;
    for (int i = 0; i < 2; ++i) {
        sw->data[i] = (uint8_t *)l.base + l.offset[i];
        sw->linesize[i] = (int)l.pitch[i];
    }
    int err = av_hwframe_get_buffer(e->frames, f, 0);
    if (err >= 0)
        err = av_hwframe_transfer_data(f, sw, 0);
    av_frame_free(&sw);
    ops->unlock(source);
    ops->release(source);
    if (err < 0) {
        av_frame_free(&f);
        return err;
    }
    ++e->stats.cpu_copies;
    return submit_frame(e, f);
}

int bva_encoder_flush(bva_encoder *e)
{
    if (!e || !e->codec)
        return AVERROR(EINVAL);
    e->in_encode_call = 1;
    int r = avcodec_send_frame(e->codec, NULL);
    e->in_encode_call = 0;
    if (r < 0 && r != AVERROR_EOF)
        return r;
    return drain_packets(e);
}

void bva_encoder_get_stats(const bva_encoder *e, bva_encoder_stats *out)
{
    if (!out)
        return;
    if (!e) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = e->stats;
}

const AVCodecContext *bva_encoder_codec_context(const bva_encoder *e)
{
    return e ? e->codec : NULL;
}

void bva_encoder_destroy(bva_encoder **ep)
{
    if (!ep || !*ep)
        return;
    bva_encoder *e = *ep;
    *ep = NULL;

    /* Freeing AVCodecContext releases any retained reference pictures and
     * invokes their AVBufferRef release callbacks while VADisplay is active. */
    if (e->codec)
        avcodec_free_context(&e->codec);
    remove_sync_hook(e);
    if (e->context != VA_INVALID_ID)
        vaDestroyContext(e->display, e->context);
    if (e->config != VA_INVALID_ID)
        vaDestroyConfig(e->display, e->config);
    av_buffer_unref(&e->frames);
    av_buffer_unref(&e->device);
    if (e->output && fclose(e->output) != 0)
        fputs("#781 fatal: close output failed\n", stderr);
    free(e);
}

static void die_av(int status, const char *why)
{
    if (status >= 0)
        return;
    char error[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(status, error, sizeof(error));
    fprintf(stderr, "#781 %s: %s\n", why, error);
    exit(1);
}

bva_encoder *bva_encoder_open(const char *device, const char *output, int mbps, int lp)
{
    if (!output) {
        fputs("#781 fatal: output path required\n", stderr);
        exit(1);
    }
    bva_encoder_config cfg = {
        .device = device,
        .output = output,
        .mbps = mbps,
        .low_power = lp,
        .async_depth = 1,
    };
    bva_encoder *e = NULL;
    die_av(bva_encoder_create(&e, &cfg), "encoder open");
    return e;
}

void bva_encoder_source(bva_encoder *e, const bva_source_ops *ops, void *source)
{
    die_av(bva_encoder_submit_source(e, ops, source), "submit hardware source");
}

void bva_encoder_nv12(bva_encoder *e, const bva_source_ops *ops, void *source, int copied)
{
    die_av(bva_encoder_submit_nv12(e, ops, source, copied), "submit NV12 source");
}

void bva_encoder_close(bva_encoder *e)
{
    die_av(bva_encoder_flush(e), "flush encoder");
    bva_encoder_stats s = e->stats;
    if (e->output) {
        if (fclose(e->output) != 0) {
            fputs("#781 fatal: close output\n", stderr);
            exit(1);
        }
        e->output = NULL;
    }
    bva_encoder_destroy(&e);
    fprintf(stderr,
            "#781 frames=%u imports=%u uploads=%u vpp=%u wait_calls=%llu wait_total_ns=%llu wait_mean_ns=%.0f wait_max_ns=%llu visible=1920x1080 allocation=1920x1088\n",
            s.frames, s.imports, s.cpu_copies, s.vpp_passes,
            (unsigned long long)s.wait_calls, (unsigned long long)s.total_wait_ns,
            s.wait_calls ? (double)s.total_wait_ns / (double)s.wait_calls : 0.0,
            (unsigned long long)s.max_wait_ns);
}
