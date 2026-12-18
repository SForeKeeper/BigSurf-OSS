// bsv-dec (#112 stage V2): decode a clip with libavcodec, either on the GPU
// through FFmpeg's Vulkan Video hwaccel on Mesa ANV (--vk) or with libavcodec's software decoder (--sw), and write
// one line of checksums per frame (adler32 as FATE's framecrc, MD5 as FATE's framemd5, SHA-256) plus, optionally,
// the raw pictures. Both modes hash the same canonical layout: planar, tightly packed, 8-bit samples as bytes and
// 10-bit samples as little-endian 16-bit values (yuv420p / yuv420p10le for 4:2:0), so --vk and --sw outputs of a
// bit-exact decode are identical line for line. The hardware download comes back as NV12 or P010 and is
// de-interleaved (P010's value is in the high 10 bits) into that layout.
//
// --vk loads the ICD with dlopen (no Khronos loader, no ICD file), sets ANV_DEBUG=video-decode before the instance,
// creates the instance and a device with a graphics/transfer and a video decode queue family itself, and hands
// them to libavcodec as an AVVulkanDeviceContext. There is no silent fallback: a frame that is not a Vulkan frame
// fails the run.
//
//   bsv-dec (--sw | --vk ICD.dylib) [--frames N] [--threads N] [--raw OUT.yuv] INPUT OUT.sums
// Exit: 0 decoded; 1 a decode, device or output error; 2 usage.
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "bsv_vk.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/adler32.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/md5.h>
#include <libavutil/pixdesc.h>
#include <libavutil/sha.h>

static int usage(void)
{
    fprintf(stderr, "usage: bsv-dec (--sw | --vk ICD.dylib) [--frames N] [--threads N] [--raw OUT.yuv] INPUT OUT.sums\n");
    return 2;
}

static double now_ms(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}
static double cpu_ms(void)
{
    struct rusage r; getrusage(RUSAGE_SELF, &r);
    return (double)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1e3 + (double)(r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e3;
}

// ---- Vulkan device on ANV: bsv_vk.c (shared with libbsvdec_vt.dylib's vulkan back end) -------------------------

static void vk_log(const char *fmt, ...)
{
    va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); fputc('\n', stderr); va_end(a);
}

// ---- canonical picture and checksums ----------------------------------------------------------------------------

typedef struct { uint8_t *buf; size_t size, cap; const char *fmt; } canon;

static int canonicalize(const AVFrame *f, canon *o)
{
    const int w = f->width, h = f->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
    size_t need;
    if (f->format == AV_PIX_FMT_NV12 || f->format == AV_PIX_FMT_P010LE) {
        const int bps = f->format == AV_PIX_FMT_NV12 ? 1 : 2;
        need = (size_t)bps * ((size_t)w * h + 2 * (size_t)cw * ch);
        o->fmt = bps == 1 ? "yuv420p" : "yuv420p10le";
    } else {
        const int s = av_image_get_buffer_size(f->format, w, h, 1);
        if (s < 0) return s;
        need = (size_t)s;
        o->fmt = av_get_pix_fmt_name(f->format);
    }
    if (need > o->cap) { free(o->buf); o->buf = malloc(need); o->cap = o->buf ? need : 0; if (!o->buf) return AVERROR(ENOMEM); }
    o->size = need;
    if (f->format == AV_PIX_FMT_NV12) {
        uint8_t *y = o->buf, *u = y + (size_t)w * h, *v = u + (size_t)cw * ch;
        for (int r = 0; r < h; r++) memcpy(y + (size_t)r * w, f->data[0] + (ptrdiff_t)r * f->linesize[0], (size_t)w);
        for (int r = 0; r < ch; r++) {
            const uint8_t *s = f->data[1] + (ptrdiff_t)r * f->linesize[1];
            for (int x = 0; x < cw; x++) { u[(size_t)r * cw + x] = s[2 * x]; v[(size_t)r * cw + x] = s[2 * x + 1]; }
        }
    } else if (f->format == AV_PIX_FMT_P010LE) {
        uint16_t *y = (uint16_t *)o->buf, *u = y + (size_t)w * h, *v = u + (size_t)cw * ch;
        for (int r = 0; r < h; r++) {
            const uint16_t *s = (const uint16_t *)(f->data[0] + (ptrdiff_t)r * f->linesize[0]);
            for (int x = 0; x < w; x++) y[(size_t)r * w + x] = (uint16_t)(s[x] >> 6);
        }
        for (int r = 0; r < ch; r++) {
            const uint16_t *s = (const uint16_t *)(f->data[1] + (ptrdiff_t)r * f->linesize[1]);
            for (int x = 0; x < cw; x++) { u[(size_t)r * cw + x] = (uint16_t)(s[2 * x] >> 6); v[(size_t)r * cw + x] = (uint16_t)(s[2 * x + 1] >> 6); }
        }
    } else {
        const int s = av_image_copy_to_buffer(o->buf, (int)need, (const uint8_t *const *)f->data, f->linesize, f->format, w, h, 1);
        if (s < 0) return s;
    }
    return 0;
}

static void hex(const uint8_t *d, int n, char *out)
{
    for (int i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

int main(int argc, char **argv)
{
    const char *icd = NULL, *raw_path = NULL;
    int sw = 0, threads = 1;
    long max_frames = -1;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] == '-'; i++) {
        if (!strcmp(argv[i], "--sw")) sw = 1;
        else if (!strcmp(argv[i], "--vk") && i + 1 < argc) icd = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) max_frames = atol(argv[++i]);
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--raw") && i + 1 < argc) raw_path = argv[++i];
        else return usage();
    }
    if (argc - i != 2 || sw == !!icd) return usage();
    const char *input = argv[i], *sums_path = argv[i + 1];
    av_log_set_level(AV_LOG_ERROR);

    AVFormatContext *fmt = NULL;
    int e = avformat_open_input(&fmt, input, NULL, NULL);
    if (e < 0) { fprintf(stderr, "open %s: %s\n", input, av_err2str(e)); return 1; }
    if ((e = avformat_find_stream_info(fmt, NULL)) < 0) { fprintf(stderr, "stream info: %s\n", av_err2str(e)); return 1; }
    const AVCodec *codec = NULL;
    const int si = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (si < 0 || !codec) { fprintf(stderr, "no decodable video stream in %s\n", input); return 1; }
    // AV1: libdav1d (libavcodec's default) in software; libavcodec's own decoder, which decodes only through a
    // hwaccel, on the GPU.
    if (!sw && codec->id == AV_CODEC_ID_AV1 && !(codec = avcodec_find_decoder_by_name("av1"))) { fprintf(stderr, "no av1 decoder\n"); return 1; }
    AVCodecContext *c = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(c, fmt->streams[si]->codecpar);
    c->thread_count = threads;
    // The exact conformance window, as FATE's references (the ffmpeg tool crops in its filter graph); without the
    // flag libavcodec rounds a left offset down to keep the data pointers aligned.
    c->flags |= AV_CODEC_FLAG_UNALIGNED;
    if (!sw) {
        c->hw_device_ctx = bsv_vk_device(icd, 0, vk_log);
        if (!c->hw_device_ctx) return 1;
        c->get_format = bsv_vk_pick_format;
    }
    if ((e = avcodec_open2(c, codec, NULL)) < 0) { fprintf(stderr, "avcodec_open2 %s: %s\n", codec->name, av_err2str(e)); return 1; }

    FILE *sums = fopen(sums_path, "w"), *raw = raw_path ? fopen(raw_path, "wb") : NULL;
    if (!sums || (raw_path && !raw)) { fprintf(stderr, "cannot write %s\n", sums ? raw_path : sums_path); return 1; }
    fprintf(sums, "# bsv-dec %s codec %s %dx%d input %s\n", sw ? "sw" : "vk", codec->name, c->width, c->height, input);
    fprintf(sums, "# frame pts width height layout bytes adler32 md5 sha256\n");

    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc(), *down = av_frame_alloc();
    canon cv = { 0 };
    struct AVSHA *sha = av_sha_alloc();
    long frames = 0;
    int bad = 0, eof = 0;
    const double t0 = now_ms(), c0 = cpu_ms();
    while (!bad && (max_frames < 0 || frames < max_frames)) {
        if (!eof) {
            e = av_read_frame(fmt, pkt);
            if (e == AVERROR_EOF) { eof = 1; avcodec_send_packet(c, NULL); }
            else if (e < 0) { fprintf(stderr, "read: %s\n", av_err2str(e)); bad = 1; break; }
            else if (pkt->stream_index != si) { av_packet_unref(pkt); continue; }
            else {
                e = avcodec_send_packet(c, pkt);
                av_packet_unref(pkt);
                if (e < 0 && e != AVERROR(EAGAIN)) { fprintf(stderr, "send_packet: %s\n", av_err2str(e)); bad = 1; break; }
            }
        }
        for (;;) {
            e = avcodec_receive_frame(c, frame);
            if (e == AVERROR(EAGAIN)) break;
            if (e == AVERROR_EOF) goto done;
            if (e < 0) { fprintf(stderr, "receive_frame: %s\n", av_err2str(e)); bad = 1; break; }
            const AVFrame *pic = frame;
            if (!sw) {
                if (frame->format != AV_PIX_FMT_VULKAN) { fprintf(stderr, "frame %ld is not a Vulkan frame (%s)\n", frames, av_get_pix_fmt_name(frame->format)); bad = 1; break; }
                av_frame_unref(down);
                if ((e = av_hwframe_transfer_data(down, frame, 0)) < 0) { fprintf(stderr, "download: %s\n", av_err2str(e)); bad = 1; break; }
                // libavcodec applies only the right and bottom of the window to a hardware frame.
                down->width = frame->width; down->height = frame->height;
                down->crop_left = frame->crop_left; down->crop_top = frame->crop_top; down->crop_right = down->crop_bottom = 0;
                if ((down->crop_left || down->crop_top) && (e = av_frame_apply_cropping(down, AV_FRAME_CROP_UNALIGNED)) < 0) {
                    fprintf(stderr, "frame %ld window: %s\n", frames, av_err2str(e)); bad = 1; break;
                }
                pic = down;
            }
            if ((e = canonicalize(pic, &cv)) < 0) { fprintf(stderr, "frame %ld layout %s: %s\n", frames, av_get_pix_fmt_name(pic->format), av_err2str(e)); bad = 1; break; }
            uint8_t md5[16], sh[32]; char md5x[33], shx[65];
            av_md5_sum(md5, cv.buf, cv.size);
            av_sha_init(sha, 256); av_sha_update(sha, cv.buf, cv.size); av_sha_final(sha, sh);
            hex(md5, 16, md5x); hex(sh, 32, shx);
            fprintf(sums, "%ld %" PRId64 " %d %d %s %zu 0x%08" PRIx32 " %s %s\n", frames, frame->pts, pic->width, pic->height, cv.fmt,
                    cv.size, (uint32_t)av_adler32_update(0, cv.buf, cv.size), md5x, shx);
            if (raw && fwrite(cv.buf, 1, cv.size, raw) != cv.size) { fprintf(stderr, "raw write failed\n"); bad = 1; }
            av_frame_unref(frame);
            if (++frames == max_frames) break;
        }
    }
done:;
    const double wall = now_ms() - t0, cpu = cpu_ms() - c0;
    fprintf(sums, "# frames %ld wall_ms %.1f ms_per_frame %.3f cpu_ms %.1f%s\n", frames, wall, frames ? wall / (double)frames : 0.0, cpu,
            bad ? " FAILED" : "");
    fprintf(stderr, "bsv-dec %s: %ld frames, %.3f ms/frame, CPU %.1f ms%s\n", sw ? "sw" : "vk", frames, frames ? wall / (double)frames : 0.0, cpu,
            bad ? ", FAILED" : "");
    if (fclose(sums) || (raw && fclose(raw))) bad = 1;
    free(cv.buf); av_free(sha);
    av_frame_free(&frame); av_frame_free(&down); av_packet_free(&pkt);
    avcodec_free_context(&c);
    avformat_close_input(&fmt);
    return bad || !frames;
}
