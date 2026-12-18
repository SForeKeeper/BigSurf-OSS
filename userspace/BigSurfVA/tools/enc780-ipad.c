/* SPDX-License-Identifier: MIT
 * #780: H.264 encode time for the iPad Pro 12.9" stream, input from memory.
 *
 *   enc780-ipad DEVICE OUT.h264 --mode upload|userptr --fps 90|120
 *       (--qp N | --auto-qp MBPS | --cbr MBPS) [--size 2732x2048] [--frames 300] [--gop 30]
 *       [--quality N] [--warmup N] [--csv FILE]
 *   enc780-ipad --generate-only REF.nv12 [--size WxH] [--frames N]
 *
 * Encoder: FFmpeg h264_vaapi as Hecate opens it (High, no B, async_depth 1, level from FFmpeg's
 * guess for the size and rate, so 5.2 at 90 Hz and 6.0 at 120 Hz at 2732x2048), IDR every --gop.
 * --gop 0 is the streaming GOP (Sunshine's VA-API path): one GOP of 32767 frames, IDR only at the first timed
 * frame (forced, as an IDR request would be), P after it.
 * --warmup N encodes N untimed, unwritten frames on the same encoder first (its first frames allocate and bind
 * its reference and coded buffers: 15-28 ms in the first reading); the first timed frame is then a forced IDR.
 * Input: the same deterministic NV12 frames (integer generator, identical on any host), made
 * before each frame's clock starts.
 *   upload   av_hwframe_transfer_data into a pool surface (derive, vaMapBuffer2 WRITE, CPU copy,
 *            unmap), Hecate's present path;
 *   userptr  4 page-aligned linear NV12 buffers imported once as VA user-pointer surfaces (#461),
 *            no CPU pixel copy.
 * Per frame: upload = frame in memory to surface ready; encode = send_frame to its packet out
 * (submission, VDEnc, sync, bitstream map); total = both. Encode is split by timing the driver's own vtable
 * entries while a frame's encode clock runs: submit = vaCreateBuffer/RenderPicture/BeginPicture/EndPicture/
 * DestroyBuffer (EndPicture builds and executes the batch), wait = vaSyncBuffer/vaSyncSurface(2) (GPU time left
 * after submit plus the fence wake-up), readback = vaMapBuffer(2)/vaUnmapBuffer of the coded buffer (status report
 * and bitstream), other = the rest (FFmpeg's own work, packet copy). --auto-qp picks the CQP whose first GOP
 * lands in 40..80 Mbps nearest MBPS before the timed run; --cbr uses HuC rate control.
 * --generate-only writes the visible frames for the host's decode/PSNR check, without VA.
 */
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/opt.h>
#include <va/va.h>
#include <va/va_backend.h>
#include "bva_input.h"
#include <getopt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RING 4
/* Fresh-noise band height (1/16 of the frame) and amplitude: x264 superfast gives 67 Mbps at QP 26, 90 Hz. */
#define BAND_DIV 16
#define NOISE_MASK 15

static void die(const char *why)
{
    fprintf(stderr, "enc780 fatal: %s\n", why);
    exit(1);
}
static void av(int status, const char *why)
{
    if (status < 0) {
        char error[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(status, error, sizeof(error));
        fprintf(stderr, "enc780 fatal: %s: %s\n", why, error);
        exit(1);
    }
}
static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* Frame n: an 8x8-block texture that scrolls (motion the encoder can predict), a band of fresh
 * low-amplitude noise every frame (bits P frames must spend) and drifting chroma. Integer only. */
static uint32_t hash32(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16;
    return x;
}
static void generate(uint8_t *y, uint8_t *uv, size_t pitch, unsigned w, unsigned h, unsigned n)
{
    const unsigned dx = n * 7, dy = n * 3, band0 = (n * 37) % h, band = h / BAND_DIV;
    for (unsigned row = 0; row < h; ++row) {
        uint8_t *line = y + row * pitch;
        const unsigned fresh = (row + h - band0) % h < band;
        for (unsigned col = 0; col < w; ++col) {
            uint32_t t = hash32((((row + dy) >> 3) & 255) * 256 + (((col + dx) >> 3) & 255));
            unsigned v = 48 + (t & 127) + ((col + dx) & 15);
            if (fresh) v = 96 + (hash32(n * 0x9e3779b9U + row * 4096 + col) & NOISE_MASK);
            line[col] = (uint8_t)v;
        }
    }
    for (unsigned row = 0; row < h / 2; ++row) {
        uint8_t *line = uv + row * pitch;
        for (unsigned col = 0; col < w; col += 2) {
            line[col] = (uint8_t)(96 + ((col / 2 + n) & 63));
            line[col + 1] = (uint8_t)(160 - ((row + n) & 63));
        }
    }
}

typedef struct {
    const char *device, *output, *mode, *csv;
    unsigned width, height, fps, frames, gop, quality, warmup;
    int qp, auto_mbps, cbr_mbps;
} options;

typedef struct {
    AVBufferRef *device, *frames;
    VADisplay display;
    uint8_t *buffer[RING];
    bva_input input[RING];
    bva_layout layout[RING];
    size_t pitch, bytes;
    AVFrame *sw;
} encoder_io;

typedef struct {
    unsigned bytes, key;
    uint64_t upload_ns, encode_ns, submit_ns, wait_ns, readback_ns;
} frame_time;

/* Driver vtable split of the encode phase (see the header). Single-threaded: FFmpeg calls these from
 * avcodec_send_frame/receive_packet on this thread. */
static struct VADriverVTable real;
static struct { int on; uint64_t submit, wait, readback; } ph;
#define TIMED(field, call)                                  \
    do {                                                    \
        if (!ph.on) return call;                            \
        const uint64_t a_ = now_ns();                       \
        const VAStatus s_ = call;                           \
        ph.field += now_ns() - a_;                          \
        return s_;                                          \
    } while (0)
static VAStatus w_create(VADriverContextP x, VAContextID c, VABufferType t, unsigned size, unsigned n, void *d,
                         VABufferID *b) { TIMED(submit, real.vaCreateBuffer(x, c, t, size, n, d, b)); }
static VAStatus w_destroy(VADriverContextP x, VABufferID b) { TIMED(submit, real.vaDestroyBuffer(x, b)); }
static VAStatus w_begin(VADriverContextP x, VAContextID c, VASurfaceID s) { TIMED(submit, real.vaBeginPicture(x, c, s)); }
static VAStatus w_render(VADriverContextP x, VAContextID c, VABufferID *b, int n)
{ TIMED(submit, real.vaRenderPicture(x, c, b, n)); }
static VAStatus w_end(VADriverContextP x, VAContextID c) { TIMED(submit, real.vaEndPicture(x, c)); }
static VAStatus w_sync(VADriverContextP x, VASurfaceID s) { TIMED(wait, real.vaSyncSurface(x, s)); }
static VAStatus w_sync2(VADriverContextP x, VASurfaceID s, uint64_t ns) { TIMED(wait, real.vaSyncSurface2(x, s, ns)); }
static VAStatus w_syncbuf(VADriverContextP x, VABufferID b, uint64_t ns) { TIMED(wait, real.vaSyncBuffer(x, b, ns)); }
static VAStatus w_map(VADriverContextP x, VABufferID b, void **p) { TIMED(readback, real.vaMapBuffer(x, b, p)); }
static VAStatus w_map2(VADriverContextP x, VABufferID b, void **p, uint32_t f)
{ TIMED(readback, real.vaMapBuffer2(x, b, p, f)); }
static VAStatus w_unmap(VADriverContextP x, VABufferID b) { TIMED(readback, real.vaUnmapBuffer(x, b)); }

static void wrap_driver(VADisplay display)
{
    struct VADriverVTable *v = ((VADisplayContextP)display)->pDriverContext->vtable;
    real = *v;
    v->vaCreateBuffer = w_create; v->vaDestroyBuffer = w_destroy; v->vaBeginPicture = w_begin;
    v->vaRenderPicture = w_render; v->vaEndPicture = w_end; v->vaSyncSurface = w_sync;
    v->vaMapBuffer = w_map; v->vaUnmapBuffer = w_unmap;
    if (real.vaSyncSurface2) v->vaSyncSurface2 = w_sync2;
    if (real.vaSyncBuffer) v->vaSyncBuffer = w_syncbuf;
    if (real.vaMapBuffer2) v->vaMapBuffer2 = w_map2;
}

static void noop(void *p) { (void)p; }
static int ready(void *p) { (void)p; return 0; }
static int describe(void *p, bva_layout *out) { *out = *(bva_layout *)p; return 0; }
static const bva_source_ops source_ops = {noop, ready, ready, describe, noop, noop};
static void keep_surface(void *opaque, uint8_t *data) { (void)opaque; (void)data; }

static AVCodecContext *open_codec(const options *o, encoder_io *io, int qp)
{
    const AVCodec *codec = avcodec_find_encoder_by_name("h264_vaapi");
    if (!codec) die("h264_vaapi missing");
    AVCodecContext *c = avcodec_alloc_context3(codec);
    if (!c) die("codec allocation");
    c->width = (int)o->width; c->height = (int)o->height; c->pix_fmt = AV_PIX_FMT_VAAPI;
    c->time_base = (AVRational){1, (int)o->fps}; c->framerate = (AVRational){(int)o->fps, 1};
    c->gop_size = o->gop ? (int)o->gop : 32767; c->max_b_frames = 0; c->profile = AV_PROFILE_H264_HIGH;
    c->slices = 1;
    c->color_range = AVCOL_RANGE_MPEG; c->colorspace = AVCOL_SPC_BT709;
    c->color_primaries = AVCOL_PRI_BT709; c->color_trc = AVCOL_TRC_BT709;
    c->hw_frames_ctx = av_buffer_ref(io->frames);
    if (!c->hw_frames_ctx) die("codec hwframes ref");
    if (o->cbr_mbps) {
        c->bit_rate = c->rc_max_rate = (int64_t)o->cbr_mbps * 1000000;
        c->rc_buffer_size = (int)(c->bit_rate / o->fps);
        av(av_opt_set(c->priv_data, "rc_mode", "CBR", 0), "CBR");
    } else {
        av(av_opt_set(c->priv_data, "rc_mode", "CQP", 0), "CQP");
        av(av_opt_set_int(c->priv_data, "qp", qp, 0), "qp");
        c->i_quant_factor = 1; c->i_quant_offset = 0;
    }
    if (o->quality) av(av_opt_set_int(c->priv_data, "quality", o->quality, 0), "quality");
    av(av_opt_set_int(c->priv_data, "low_power", 0, 0), "low_power");
    av(av_opt_set_int(c->priv_data, "async_depth", 1, 0), "async_depth");
    av(av_opt_set_int(c->priv_data, "idr_interval", 0, 0), "idr_interval");
    av(av_opt_set_int(c->priv_data, "sei", 0, 0), "sei");
    av(avcodec_open2(c, codec, NULL), "encoder open");
    return c;
}

/* One frame: input made (untimed), then upload and encode timed separately. */
static void encode_frame(const options *o, encoder_io *io, AVCodecContext *c, unsigned n, int64_t pts,
                         int force_idr, AVPacket *pkt, FILE *out, frame_time *t)
{
    const int userptr = !strcmp(o->mode, "userptr");
    uint8_t *y, *uv;
    if (userptr) { y = io->buffer[n % RING]; uv = y + io->layout[0].offset[1]; }
    else { y = io->sw->data[0]; uv = io->sw->data[1]; }
    generate(y, uv, io->pitch, o->width, o->height, n);

    uint64_t t0 = now_ns();
    AVFrame *f = av_frame_alloc();
    if (!f) die("frame allocation");
    if (userptr) {
        f->format = AV_PIX_FMT_VAAPI; f->width = (int)o->width; f->height = (int)o->height;
        f->hw_frames_ctx = av_buffer_ref(io->frames);
        f->buf[0] = av_buffer_create((uint8_t *)&io->input[n % RING], sizeof(bva_input), keep_surface, NULL, 0);
        if (!f->hw_frames_ctx || !f->buf[0]) die("import frame refs");
        f->data[3] = (uint8_t *)(uintptr_t)io->input[n % RING].surface;
    } else {
        av(av_hwframe_get_buffer(io->frames, f, 0), "pool surface");
        av(av_hwframe_transfer_data(f, io->sw, 0), "NV12 upload");
    }
    uint64_t t1 = now_ns();
    f->pts = pts;
    if (force_idr) f->pict_type = AV_PICTURE_TYPE_I;
    ph.submit = ph.wait = ph.readback = 0;
    ph.on = 1;
    f->color_range = AVCOL_RANGE_MPEG; f->colorspace = AVCOL_SPC_BT709;
    f->color_primaries = AVCOL_PRI_BT709; f->color_trc = AVCOL_TRC_BT709;
    av(avcodec_send_frame(c, f), "send frame");
    av_frame_free(&f);
    int r = avcodec_receive_packet(c, pkt);
    if (r == AVERROR(EAGAIN)) die("async_depth 1 returned no packet for its frame");
    av(r, "receive packet");
    uint64_t t2 = now_ns();
    ph.on = 0;
    if (pkt->pts != pts) die("packet out of order");
    t->bytes = (unsigned)pkt->size; t->key = !!(pkt->flags & AV_PKT_FLAG_KEY);
    t->upload_ns = t1 - t0; t->encode_ns = t2 - t1;
    t->submit_ns = ph.submit; t->wait_ns = ph.wait; t->readback_ns = ph.readback;
    if (out && fwrite(pkt->data, 1, (size_t)pkt->size, out) != (size_t)pkt->size) die("write packet");
    av_packet_unref(pkt);
}

static unsigned sps_level(const char *path)
{
    FILE *f = fopen(path, "rb");
    uint8_t b[4096];
    size_t n = f ? fread(b, 1, sizeof(b), f) : 0;
    if (f) fclose(f);
    for (size_t i = 0; i + 6 < n; ++i)
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1 && (b[i + 3] & 0x1f) == 7) return b[i + 6];
    return 0;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
/* Nearest-rank percentile over frames 1..n-1 (frame 0 carries encoder setup). */
static double pct_ms(const frame_time *t, unsigned n, int which, unsigned pct)
{
    uint64_t *v = malloc(sizeof(uint64_t) * n);
    if (!v) die("stats allocation");
    for (unsigned i = 1; i < n; ++i)
        v[i - 1] = which == 0 ? t[i].upload_ns : which == 1 ? t[i].encode_ns : which == 2 ? t[i].upload_ns + t[i].encode_ns
                 : which == 3 ? t[i].submit_ns : which == 4 ? t[i].wait_ns : which == 5 ? t[i].readback_ns
                 : t[i].encode_ns - t[i].submit_ns - t[i].wait_ns - t[i].readback_ns;
    qsort(v, n - 1, sizeof(uint64_t), cmp_u64);
    unsigned rank = (pct * (n - 1) + 99) / 100;
    double ms = v[rank ? rank - 1 : 0] / 1e6;
    free(v);
    return ms;
}

static void open_io(const options *o, encoder_io *io)
{
    av(av_hwdevice_ctx_create(&io->device, AV_HWDEVICE_TYPE_VAAPI, o->device, NULL, 0), "VAAPI device");
    io->display = ((AVVAAPIDeviceContext *)((AVHWDeviceContext *)io->device->data)->hwctx)->display;
    wrap_driver(io->display);
    io->frames = av_hwframe_ctx_alloc(io->device);
    if (!io->frames) die("hwframes allocation");
    AVHWFramesContext *frames = (AVHWFramesContext *)io->frames->data;
    frames->format = AV_PIX_FMT_VAAPI; frames->sw_format = AV_PIX_FMT_NV12;
    frames->width = (int)o->width; frames->height = (int)o->height; frames->initial_pool_size = 0;
    av(av_hwframe_ctx_init(io->frames), "hwframes initialization");
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    io->pitch = (o->width + 63) & ~(size_t)63;
    const size_t ysize = io->pitch * o->height;
    io->bytes = ((ysize * 3 / 2) + page - 1) / page * page;
    if (!strcmp(o->mode, "userptr")) {
        for (unsigned i = 0; i < RING; ++i) {
            void *p = NULL;
            if (posix_memalign(&p, page, io->bytes)) die("userptr allocation");
            memset(p, 0, io->bytes);
            io->buffer[i] = p;
            io->layout[i] = (bva_layout){.base = (uintptr_t)p, .size = io->bytes, .page_size = page,
                .fourcc = VA_FOURCC_NV12, .width = o->width, .height = o->height, .planes = 2,
                .pitch = {io->pitch, io->pitch}, .offset = {0, ysize}};
            bva_result r = bva_input_open(&io->input[i], io->display, &source_ops, &io->layout[i]);
            if (r != BVA_OK) {
                fprintf(stderr, "enc780 fatal: user-pointer import %u: bva_result %d VAStatus %d\n", i, r,
                        io->input[i].va_status);
                exit(1);
            }
        }
    } else {
        io->sw = av_frame_alloc();
        if (!io->sw) die("software frame allocation");
        io->sw->format = AV_PIX_FMT_NV12; io->sw->width = (int)o->width; io->sw->height = (int)o->height;
        av(av_frame_get_buffer(io->sw, 64), "software frame buffer");
        if ((size_t)io->sw->linesize[0] != (size_t)io->sw->linesize[1]) die("software frame pitches differ");
        io->pitch = (size_t)io->sw->linesize[0];
    }
}

/* CQP whose first GOP at this rate lands in 40..80 Mbps, nearest the target. */
static int choose_qp(const options *o, encoder_io *io)
{
    int lo = 10, hi = 51, best = -1;
    const unsigned frames = o->gop ? o->gop : 30;	/* streaming GOP: its first 30 frames, one IDR */
    double best_err = 1e30;
    AVPacket *pkt = av_packet_alloc();
    frame_time t;
    if (!pkt) die("packet allocation");
    while (lo <= hi) {
        int qp = (lo + hi) / 2;
        AVCodecContext *c = open_codec(o, io, qp);
        uint64_t bytes = 0;
        for (unsigned n = 0; n < frames; ++n) { encode_frame(o, io, c, n, n, 0, pkt, NULL, &t); bytes += t.bytes; }
        avcodec_free_context(&c);
        double mbps = bytes * 8.0 * o->fps / frames / 1e6;
        fprintf(stderr, "enc780 calibrate qp=%d frames=%u mbps=%.2f\n", qp, frames, mbps);
        double err = mbps > o->auto_mbps ? mbps - o->auto_mbps : o->auto_mbps - mbps;
        if (mbps >= 40 && mbps <= 80 && err < best_err) { best = qp; best_err = err; }
        if (mbps > o->auto_mbps) lo = qp + 1; else hi = qp - 1;
    }
    av_packet_free(&pkt);
    if (best < 0) die("no CQP in 10..51 gives 40..80 Mbps for this content");
    return best;
}

static void usage(void)
{
    fputs("usage: enc780-ipad DEVICE OUT.h264 --mode upload|userptr --fps 90|120 (--qp N | --auto-qp MBPS | "
          "--cbr MBPS) [--size WxH] [--frames N] [--gop N|0] [--quality N] [--warmup N] [--csv FILE]\n"
          "       enc780-ipad --generate-only REF.nv12 [--size WxH] [--frames N]\n", stderr);
    exit(2);
}

int main(int argc, char **argv)
{
    options o = {.width = 2732, .height = 2048, .frames = 300, .gop = 30, .qp = -1};
    const char *generate_only = NULL;
    static const struct option longs[] = {
        {"mode", 1, 0, 'm'}, {"fps", 1, 0, 'f'}, {"qp", 1, 0, 'q'}, {"auto-qp", 1, 0, 'a'},
        {"cbr", 1, 0, 'c'}, {"size", 1, 0, 's'}, {"frames", 1, 0, 'n'}, {"gop", 1, 0, 'g'},
        {"quality", 1, 0, 'Q'}, {"warmup", 1, 0, 'w'}, {"csv", 1, 0, 'v'}, {"generate-only", 1, 0, 'G'}, {0, 0, 0, 0}};
    for (int ch; (ch = getopt_long(argc, argv, "", longs, NULL)) != -1;) {
        switch (ch) {
        case 'm': o.mode = optarg; break;
        case 'f': o.fps = (unsigned)atoi(optarg); break;
        case 'q': o.qp = atoi(optarg); break;
        case 'a': o.auto_mbps = atoi(optarg); break;
        case 'c': o.cbr_mbps = atoi(optarg); break;
        case 's': if (sscanf(optarg, "%ux%u", &o.width, &o.height) != 2) usage(); break;
        case 'n': o.frames = (unsigned)atoi(optarg); break;
        case 'g': o.gop = (unsigned)atoi(optarg); break;
        case 'Q': o.quality = (unsigned)atoi(optarg); break;
        case 'w': o.warmup = (unsigned)atoi(optarg); break;
        case 'v': o.csv = optarg; break;
        case 'G': generate_only = optarg; break;
        default: usage();
        }
    }
    if (!o.width || !o.height || (o.width & 1) || (o.height & 1) || o.frames < 2) usage();
    if (generate_only) {
        if (optind != argc) usage();
        FILE *ref = fopen(generate_only, "wbx");
        uint8_t *y = malloc((size_t)o.width * o.height * 3 / 2);
        if (!ref || !y) die("create reference (must not exist)");
        for (unsigned n = 0; n < o.frames; ++n) {
            generate(y, y + (size_t)o.width * o.height, o.width, o.width, o.height, n);
            if (fwrite(y, 1, (size_t)o.width * o.height * 3 / 2, ref) != (size_t)o.width * o.height * 3 / 2)
                die("write reference");
        }
        if (fclose(ref)) die("close reference");
        printf("enc780 reference frames=%u size=%ux%u nv12 %s\n", o.frames, o.width, o.height, generate_only);
        return 0;
    }
    if (argc - optind != 2 || !o.mode || (strcmp(o.mode, "upload") && strcmp(o.mode, "userptr")) ||
        (o.fps != 90 && o.fps != 120) || o.frames < o.gop || o.warmup > 300 ||
        ((o.qp >= 0) + (o.auto_mbps > 0) + (o.cbr_mbps > 0)) != 1 || (o.qp >= 0 && o.qp > 51) ||
        (o.auto_mbps && (o.auto_mbps < 40 || o.auto_mbps > 80)) || (o.cbr_mbps && (o.cbr_mbps < 40 || o.cbr_mbps > 80)))
        usage();
    o.device = argv[optind]; o.output = argv[optind + 1];

    encoder_io io = {0};
    open_io(&o, &io);
    int qp = o.auto_mbps ? choose_qp(&o, &io) : o.qp;
    FILE *out = fopen(o.output, "wbx");
    if (!out) die("create output (must not exist)");
    frame_time *t = calloc(o.frames, sizeof(*t));
    AVPacket *pkt = av_packet_alloc();
    if (!t || !pkt) die("allocation");
    AVCodecContext *c = open_codec(&o, &io, qp);
    for (unsigned n = 0; n < o.warmup; ++n) encode_frame(&o, &io, c, n, n, 0, pkt, NULL, &t[0]);
    uint64_t start = now_ns();
    for (unsigned n = 0; n < o.frames; ++n)
        encode_frame(&o, &io, c, n, (int64_t)o.warmup + n, n == 0 && o.warmup, pkt, out, &t[n]);
    uint64_t wall = now_ns() - start;
    av(avcodec_send_frame(c, NULL), "flush");
    if (avcodec_receive_packet(c, pkt) != AVERROR_EOF) die("encoder held a packet after the last frame");
    avcodec_free_context(&c);
    av_packet_free(&pkt);
    if (fclose(out)) die("close output");
    if (!strcmp(o.mode, "userptr"))
        for (unsigned i = 0; i < RING; ++i)
            if (bva_input_close(&io.input[i]) != BVA_OK) die("user-pointer close");

    uint64_t bytes = 0;
    unsigned keys = 0;
    for (unsigned n = 0; n < o.frames; ++n) { bytes += t[n].bytes; keys += t[n].key; }
    if (o.csv) {
        FILE *csv = fopen(o.csv, "wx");
        if (!csv) die("create csv (must not exist)");
        fputs("frame,key,bytes,upload_us,encode_us,total_us,submit_us,wait_us,readback_us\n", csv);
        for (unsigned n = 0; n < o.frames; ++n)
            fprintf(csv, "%u,%u,%u,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f\n", n, t[n].key, t[n].bytes, t[n].upload_ns / 1e3,
                    t[n].encode_ns / 1e3, (t[n].upload_ns + t[n].encode_ns) / 1e3, t[n].submit_ns / 1e3,
                    t[n].wait_ns / 1e3, t[n].readback_ns / 1e3);
        if (fclose(csv)) die("close csv");
    }
    const double total_p99 = pct_ms(t, o.frames, 2, 99);
    printf("enc780 mode=%s size=%ux%u fps=%u frames=%u gop=%u warmup=%u rc=%s qp=%d quality=%u level_idc=%u idr=%u "
           "mbps=%.2f wall_ms=%.1f\n", o.mode, o.width, o.height, o.fps, o.frames, o.gop, o.warmup,
           o.cbr_mbps ? "CBR" : "CQP", o.cbr_mbps ? -1 : qp, o.quality, sps_level(o.output), keys,
           bytes * 8.0 * o.fps / o.frames / 1e6, wall / 1e6);
    printf("enc780 ms frames=1..%u upload_median=%.3f upload_p99=%.3f encode_median=%.3f encode_p99=%.3f "
           "total_median=%.3f total_p99=%.3f frame0_total=%.3f\n", o.frames - 1,
           pct_ms(t, o.frames, 0, 50), pct_ms(t, o.frames, 0, 99), pct_ms(t, o.frames, 1, 50),
           pct_ms(t, o.frames, 1, 99), pct_ms(t, o.frames, 2, 50), total_p99,
           (t[0].upload_ns + t[0].encode_ns) / 1e6);
    printf("enc780 split_ms frames=1..%u submit_median=%.3f submit_p99=%.3f wait_median=%.3f wait_p99=%.3f "
           "readback_median=%.3f readback_p99=%.3f other_median=%.3f\n", o.frames - 1, pct_ms(t, o.frames, 3, 50),
           pct_ms(t, o.frames, 3, 99), pct_ms(t, o.frames, 4, 50), pct_ms(t, o.frames, 4, 99),
           pct_ms(t, o.frames, 5, 50), pct_ms(t, o.frames, 5, 99), pct_ms(t, o.frames, 6, 50));
    {
        double idr_max = 0, idr_sum = 0, p_max = 0;
        unsigned idrs = 0;
        for (unsigned n = 1; n < o.frames; ++n) {
            const double ms = (t[n].upload_ns + t[n].encode_ns) / 1e6;
            if (t[n].key) { ++idrs; idr_sum += ms; if (ms > idr_max) idr_max = ms; }
            else if (ms > p_max) p_max = ms;
        }
        printf("enc780 types frames=1..%u idr=%u idr_mean=%.3f idr_max=%.3f p_max=%.3f\n", o.frames - 1, idrs,
               idrs ? idr_sum / idrs : 0.0, idr_max, p_max);
    }
    printf("enc780 budget total_p99=%.3f 90Hz(11.111)=%s 120Hz(8.333)=%s\n", total_p99,
           total_p99 <= 11.111 ? "within" : "over", total_p99 <= 8.333 ? "within" : "over");
    av_buffer_unref(&io.frames);
    av_buffer_unref(&io.device);
    return 0;
}
