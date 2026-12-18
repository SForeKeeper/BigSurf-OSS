/* SPDX-License-Identifier: MIT */
/* Zero-copy source and IOSurface bridge into FFmpeg's VA-API H.264 encoder.
 * Accepts BGRA or NV12 sources, imports their backing pages as VA USER_PTR
 * surfaces without CPU pixel copies, converts BGRA or unpadded NV12 on the GPU
 * via VAEntrypointVideoProc when needed, retains direct NV12 imports across
 * FFmpeg's async reference lifecycle through AVBufferRef callbacks, and records
 * per-frame encoder coded-buffer wait durations (#781, #461).
 */
#ifndef BVA_FFMPEG_H
#define BVA_FFMPEG_H

#include "bva_input.h"
#ifdef __APPLE__
#include "bva_iosurface.h"
#endif
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <stdint.h>
#include <va/va.h>

typedef struct bva_encoder bva_encoder;

/* Configuration for a single-threaded H.264 VA-API encode session.
 * Bitrates are restricted to the validated 40 and 80 Mbps CBR low-delay points
 * (100 ms VBV, 50% initial occupancy, GOP 600, forced IDR at frame 0 and 150,
 * no B-frames, High profile level 5.2). When output is NULL, encoded packets
 * are drained and counted without writing an elementary stream file.
 */
typedef struct bva_encoder_config {
    const char *device;
    const char *output;
    int mbps;
    int low_power;
    int async_depth; /* <= 0 selects 1 */
} bva_encoder_config;

/* Cumulative and most-recent counters for one bva_encoder instance.
 * All wait_* durations are monotonic nanoseconds spent inside the VA driver's
 * coded-buffer completion wait (vaapi_encode_wait in libavcodec/vaapi_encode.c),
 * excluding capability probes (VA_INVALID_ID), VPP syncs, and surface teardown.
 */
typedef struct bva_encoder_stats {
    unsigned frames;
    unsigned packets;
    unsigned imports;
    unsigned cpu_copies;
    unsigned vpp_passes;
    uint64_t last_wait_ns;
    uint64_t total_wait_ns;
    uint64_t max_wait_ns;
    uint64_t wait_calls;
} bva_encoder_stats;

/* Populate an AV_PIX_FMT_VAAPI AVFrame from an external source without CPU
 * pixel copies, replacing any prior references held by `frame`.
 *
 * Must be called from a serialized thread owning `hw_frames_ctx` and
 * `vpp_context` (which share one VADisplay).
 * - When `source` describes an NV12 layout whose dimensions equal the backing
 *   dimensions of `hw_frames_ctx`, imports it directly as a USER_PTR VA surface
 *   and attaches a self-contained AVBufferRef to `frame->buf[0]` that retains
 *   both the VA surface and source lock/use-count until the last AVFrame
 *   reference drops (`vpp_context` may be VA_INVALID_ID).
 * - When `source` describes BGRA or an NV12 layout smaller than the macroblock-
 *   aligned `hw_frames_ctx` backing (such as 1920x1080 into 1920x1088), imports
 *   the source as USER_PTR, converts `[0,0,visible_width,visible_height]` into
 *   a pool surface from `hw_frames_ctx` through `vpp_context`, syncs the VPP
 *   output, and closes the source import before returning.
 * Returns 0 on success or a negative AVERROR code on failure with `frame`
 * unreferenced and no source locks leaked.
 */
int bva_ffmpeg_prepare_source_frame(AVFrame *frame, AVBufferRef *hw_frames_ctx,
                                    VAContextID vpp_context, int visible_width,
                                    int visible_height, const bva_source_ops *ops,
                                    void *source, unsigned *imports_out,
                                    unsigned *vpp_passes_out);

#ifdef __APPLE__
/* Darwin IOSurface wrapper around bva_ffmpeg_prepare_source_frame that copies
 * the IOSurface descriptor into heap-owned AVBufferRef state so the caller need
 * not keep a stack bva_iosurface struct alive across async encoding. When
 * `wait_producer` is NULL, producer output is treated as already complete.
 */
int bva_ffmpeg_prepare_iosurface_frame(AVFrame *frame, AVBufferRef *hw_frames_ctx,
                                       VAContextID vpp_context, int visible_width,
                                       int visible_height, IOSurfaceRef surface,
                                       int (*wait_producer)(void *), void *producer,
                                       unsigned *imports_out, unsigned *vpp_passes_out);
#endif

/* Non-exiting session lifecycle for serialized callers and host tests.
 * Returns 0 on success or a negative AVERROR code on failure. Failed frame
 * submissions always release the caller's AVFrame reference so unqueued imports
 * drop their VA surface and IOSurface lock immediately, while any picture
 * already linked into AVCodecContext is released by bva_encoder_destroy.
 */
int bva_encoder_create(bva_encoder **out, const bva_encoder_config *cfg);
int bva_encoder_submit_source(bva_encoder *e, const bva_source_ops *ops, void *source);
#ifdef __APPLE__
int bva_encoder_submit_iosurface(bva_encoder *e, IOSurfaceRef surface,
                                 int (*wait_producer)(void *), void *producer);
#endif
int bva_encoder_submit_nv12(bva_encoder *e, const bva_source_ops *ops, void *source, int copied);
int bva_encoder_flush(bva_encoder *e);
void bva_encoder_get_stats(const bva_encoder *e, bva_encoder_stats *out);
const AVCodecContext *bva_encoder_codec_context(const bva_encoder *e);
void bva_encoder_destroy(bva_encoder **e);

/* Fail-fast command-line entry points used by capture-ffmpeg and
 * ffmpeg-generated. Fatal VA or codec errors exit the process so potentially
 * active GPU mappings are never reclaimed early.
 */
bva_encoder *bva_encoder_open(const char *device, const char *output, int mbps, int low_power);
void bva_encoder_source(bva_encoder *e, const bva_source_ops *ops, void *source);
void bva_encoder_nv12(bva_encoder *e, const bva_source_ops *ops, void *source, int copied);
void bva_encoder_close(bva_encoder *e);

/* Wrap an already-open bva_input in an AVBufferRef without replacing an
 * existing hwframe pool slot. Generic `source` storage is caller-owned and must
 * outlive this reference; close failure aborts to preserve GPU-mapped pages.
 */
AVBufferRef *bva_ffmpeg_owner(bva_input *input);

#endif
