// V3 harness (#112 stage V3): a clip decoded through VTDecompressionSession,
// once by Apple's decoder and once by libbsvdec_vt.dylib registered in-process, synchronously, asynchronously and
// asynchronously with temporal processing, always ended by VTDecompressionSessionFinishDelayedFrames. Passes when
// every picture libbsvdec_vt.dylib emits is identical to bsv-dec --sw's picture with the same presentation time,
// and the pictures it emits (count, order, drops) are the ones Apple's decoder emits for the same samples.
//
// VideoToolbox asks a decoder registered in-process first and does not hand the client's decoder specification to
// it (V0, #406), so one process cannot reach both decoders: `check` runs each decode as a child (`run`) of its own,
// Apple's without the registration, then compares the children's records.
//
//   vtdec_test run --decoder apple|bsv [--lib libbsvdec_vt.dylib] [--backend sw|vulkan] [--icd ICD.dylib]
//                  --mode sync|async|temporal --subtype avc1|avc3|hvc1|hev1|av01|vp09 [--end E] CLIP OUT.rec
//     --end: invalidate (the default) ends the session with VTDecompressionSessionInvalidate; idle first waits for
//     the decoder's idle line (no decode for 3 s), then invalidates; exit leaves it live and exits, as an app quit
//     with its player open. Each needs the decoder's end line once, with every picture in its ring lines.
//   vtdec_test check --lib libbsvdec_vt.dylib [--backend sw|vulkan] [--icd ICD.dylib] [--no-apple] [--gpu-copies N]
//                    CLIP REF.sums OUTDIR    (--gpu-copies: also fail unless every bsv run read gpu-copies N, #441 V5)
//   vtdec_test encode h264|hevc|hevc10 FRAMES OUT    (a clip with B-frames from VideoToolbox's encoder, Annex B)
//   vtdec_test stream-check --lib L [--backend sw|vulkan] [--icd ICD]    (real-time H.264 resize and IDR recovery)
// REF.sums is bsv-dec --sw's output for CLIP. Raw H.264/HEVC (Annex B) clips are given both sample descriptions of
// their codec (avc1 with the parameter sets in the description only, avc3 with them also in band; hvc1/hev1
// alike); an MP4/MOV clip keeps its own. Sample presentation times are the pictures' display ranks (libavcodec's
// output order), decode times the sample index. --no-apple compares the pictures only (an order check needs Apple's
// decoder, which the Surface has for H.264 and HEVC; it is for codecs it lacks). AV1 (IVF, WebM, MP4) and VP9
// (WebM, IVF) get av01/vp09 descriptions with an av1C/vpcC made from the stream; Apple's decoder for them is asked
// for with VTRegisterSupplementalVideoDecoderIfAvailable, and where there is none their order is not compared.
//   vtdec_test probe --lib libbsvdec_vt.dylib    (VTIsHardwareDecodeSupported before and after the registrations)
// Exit: 0 pass; 1 a mismatch or a failed call (named on stderr); 2 usage.
#include "../vt/bsv_dec_vt.h"
#include "../vt/bsv_nal.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/adler32.h>
#include <libavutil/md5.h>
#include <libavutil/sha.h>

extern char **environ;

static int usage(void)
{
    fprintf(stderr, "usage: vtdec_test run --decoder apple|bsv [--lib L] [--backend sw|vulkan] [--icd ICD] --mode sync|async|temporal\n"
                    "                      --subtype avc1|avc3|hvc1|hev1|av01|vp09 [--end invalidate|idle|exit] [--hold N] [--seek] [--container-hdr] CLIP OUT.rec\n"
                    "       vtdec_test check --lib L [--backend sw|vulkan] [--icd ICD] [--no-apple] [--gpu-copies N] CLIP REF.sums OUTDIR\n"
                    "       vtdec_test encode h264|hevc|hevc10|hevc-open FRAMES OUT.h264|OUT.hevc\n"
                    "       vtdec_test stream-check --lib L [--backend sw|vulkan] [--icd ICD]\n"
                    "       vtdec_test probe --lib L\n");
    return 2;
}

static double now_ms(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static void hlog(const char *fmt, ...)
{
    va_list a; va_start(a, fmt); fputs("  ", stderr); vfprintf(stderr, fmt, a); fputc('\n', stderr); va_end(a);
}

// ---- the clip: samples in decode order with their display ranks -----------------------------------------------------

typedef struct { uint8_t *d; size_t n; int key; int64_t rank; } sample;
typedef struct {
    enum AVCodecID id; int w, h, ten_bit, annexb;
    uint8_t *extradata; int extradata_size; uint32_t tag;
    int profile, level, full_range, primaries, transfer, matrix;   // AV1, VP9: for av1C / vpcC
    int b_pictures;
    sample *s; int n;
} clip;

static int load_clip(const char *path, clip *c)
{
    memset(c, 0, sizeof *c);
    AVFormatContext *fmt = NULL;
    int e = avformat_open_input(&fmt, path, NULL, NULL);
    if (e < 0 || (e = avformat_find_stream_info(fmt, NULL)) < 0) { fprintf(stderr, "open %s: %s\n", path, av_err2str(e)); return -1; }
    const AVCodec *codec = NULL;
    const int si = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (si < 0 || !codec) { fprintf(stderr, "no video stream in %s\n", path); return -1; }
    const AVCodecParameters *par = fmt->streams[si]->codecpar;
    c->id = par->codec_id; c->tag = par->codec_tag;
    if (c->id != AV_CODEC_ID_H264 && c->id != AV_CODEC_ID_HEVC && c->id != AV_CODEC_ID_AV1 && c->id != AV_CODEC_ID_VP9) {
        fprintf(stderr, "%s: only H.264, HEVC, AV1 and VP9 here\n", path); return -1;
    }
    const int nal = c->id == AV_CODEC_ID_H264 || c->id == AV_CODEC_ID_HEVC;
    c->annexb = nal && !(par->extradata_size > 6 && par->extradata[0] == 1);
    c->profile = par->profile; c->level = par->level; c->full_range = par->color_range == AVCOL_RANGE_JPEG;
    c->primaries = par->color_primaries; c->transfer = par->color_trc; c->matrix = par->color_space;
    if (!c->annexb) {
        c->extradata = malloc((size_t)par->extradata_size); memcpy(c->extradata, par->extradata, (size_t)par->extradata_size);
        c->extradata_size = par->extradata_size;
    }
    // Display ranks: libavcodec's output order, with each packet's index as its pts.
    AVCodecContext *av = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(av, par);
    av->thread_count = 1;
    av->flags |= AV_CODEC_FLAG_UNALIGNED;   // the exact conformance window, as bsv-dec
    if ((e = avcodec_open2(av, codec, NULL)) < 0) { fprintf(stderr, "avcodec_open2: %s\n", av_err2str(e)); return -1; }
    AVPacket *pkt = av_packet_alloc(); AVFrame *f = av_frame_alloc();
    int cap = 0; int64_t next_rank = 0;
    for (int eof = 0; !eof;) {
        e = av_read_frame(fmt, pkt);
        if (e == AVERROR_EOF) { eof = 1; avcodec_send_packet(av, NULL); }
        else if (e < 0) { fprintf(stderr, "read: %s\n", av_err2str(e)); return -1; }
        else if (pkt->stream_index != si) { av_packet_unref(pkt); continue; }
        else {
            if (c->n == cap) { cap = cap ? 2 * cap : 256; c->s = realloc(c->s, (size_t)cap * sizeof *c->s); }
            sample *s = &c->s[c->n];
            s->d = malloc((size_t)pkt->size); memcpy(s->d, pkt->data, (size_t)pkt->size); s->n = (size_t)pkt->size;
            s->key = !!(pkt->flags & AV_PKT_FLAG_KEY); s->rank = -1;
            pkt->pts = pkt->dts = c->n++;
            if ((e = avcodec_send_packet(av, pkt)) < 0) { fprintf(stderr, "send_packet %d: %s\n", c->n - 1, av_err2str(e)); return -1; }
            av_packet_unref(pkt);
        }
        while ((e = avcodec_receive_frame(av, f)) >= 0) {
            if (f->pts >= 0 && f->pts < c->n) c->s[f->pts].rank = next_rank++;
            c->b_pictures += f->pict_type == AV_PICTURE_TYPE_B;
            if (!c->w) { c->w = f->width; c->h = f->height; c->ten_bit = f->format == AV_PIX_FMT_YUV420P10LE; }
            av_frame_unref(f);
        }
        if (e != AVERROR(EAGAIN) && e != AVERROR_EOF) { fprintf(stderr, "receive_frame: %s\n", av_err2str(e)); return -1; }
    }
    // A sample whose picture never comes out keeps a presentation time after every shown one.
    for (int i = 0; i < c->n; i++) if (c->s[i].rank < 0) c->s[i].rank = 1000000 + i;
    av_frame_free(&f); av_packet_free(&pkt); avcodec_free_context(&av); avformat_close_input(&fmt);
    return 0;
}

// ---- Annex B to length-prefixed samples and a sample description ---------------------------------------------------

typedef struct { const uint8_t *p; size_t n; } nal;

static int split_nals(const uint8_t *d, size_t n, nal *out, int max)
{
    int k = 0; size_t i = 0, start = (size_t)-1;
    while (i + 3 <= n) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            if (start != (size_t)-1 && k < max) out[k++] = (nal){ d + start, i - start };
            i += 3; start = i; continue;
        }
        i++;
    }
    if (start != (size_t)-1 && k < max) out[k++] = (nal){ d + start, n - start };
    for (int j = 0; j < k; j++) while (out[j].n && out[j].p[out[j].n - 1] == 0) out[j].n--;   // trailing zero bytes
    return k;
}

static int nal_type(enum AVCodecID id, const nal *x) { return id == AV_CODEC_ID_HEVC ? (x->p[0] >> 1) & 0x3f : x->p[0] & 0x1f; }
static int is_param_set(enum AVCodecID id, int t) { return id == AV_CODEC_ID_HEVC ? t >= 32 && t <= 34 : t == 7 || t == 8; }
static int is_aud(enum AVCodecID id, int t) { return id == AV_CODEC_ID_HEVC ? t == 35 : t == 9; }

enum { MAX_NAL = 512, MAX_PS = 32 };

// Samples for CMSampleBuffers: 4-byte lengths; in_band keeps the parameter sets (avc3/hev1); access unit
// delimiters are dropped as MP4 writers do.
static uint8_t *to_length_prefixed(const clip *c, const sample *s, int in_band, size_t *out_n)
{
    nal x[MAX_NAL];
    const int k = split_nals(s->d, s->n, x, MAX_NAL);
    uint8_t *o = malloc(s->n + 4 * (size_t)k + 4); size_t at = 0;
    if (!o) return NULL;
    for (int j = 0; j < k; j++) {
        const int t = nal_type(c->id, &x[j]);
        if (!x[j].n || is_aud(c->id, t) || (!in_band && is_param_set(c->id, t))) continue;
        o[at] = (uint8_t)(x[j].n >> 24); o[at + 1] = (uint8_t)(x[j].n >> 16); o[at + 2] = (uint8_t)(x[j].n >> 8); o[at + 3] = (uint8_t)x[j].n;
        memcpy(o + at + 4, x[j].p, x[j].n); at += 4 + x[j].n;
    }
    *out_n = at;
    return o;
}

// av1C (AV1-ISOBMFF 2.3.3) from the stream parameters, with the sequence header OBU as configOBUs; vpcC
// (VP-Codec-ISOBMFF 2.2, version 1), as WebKit makes them for its own VP9 and AV1 sessions.
static CFDataRef codec_box(const clip *c)
{
    uint8_t b[512]; size_t n;
    if (c->id == AV_CODEC_ID_AV1) {
        b[0] = 0x81;
        b[1] = (uint8_t)((c->profile > 0 ? c->profile : 0) << 5 | (c->level > 0 ? c->level & 31 : 0));
        b[2] = (uint8_t)((c->ten_bit ? 1 : 0) << 6 | 1 << 3 | 1 << 2);   // high_bitdepth, 4:2:0, chroma position unknown
        b[3] = 0;
        n = 4;
        const uint8_t *e = c->extradata;
        if (c->extradata_size > 4 && e[0] == 0x81) { e += 4; }   // already av1C: its configOBUs
        const size_t en = c->extradata_size > 4 && c->extradata[0] == 0x81 ? (size_t)c->extradata_size - 4 : (size_t)c->extradata_size;
        if (en && en <= sizeof b - n && ((e[0] >> 3) & 15) == 1) { memcpy(b + n, e, en); n += en; }   // OBU_SEQUENCE_HEADER
    } else {
        memset(b, 0, 12);
        b[0] = 1;                                           // version 1, flags 0
        b[4] = (uint8_t)(c->ten_bit ? 2 : 0);               // profile
        b[5] = (uint8_t)(c->level > 0 ? c->level : 0);
        b[6] = (uint8_t)((c->ten_bit ? 10 : 8) << 4 | 1 << 1 | (c->full_range ? 1 : 0));   // 4:2:0 colocated with luma (0,0)
        b[7] = (uint8_t)(c->primaries > 0 ? c->primaries : 2); b[8] = (uint8_t)(c->transfer > 0 ? c->transfer : 2);
        b[9] = (uint8_t)(c->matrix > 0 ? c->matrix : 2);
        n = 12;                                             // codecIntializationDataSize 0
    }
    return CFDataCreate(NULL, b, (CFIndex)n);
}

static CMVideoFormatDescriptionRef make_format(const clip *c, uint32_t subtype, int *in_band)
{
    CMVideoFormatDescriptionRef fd = NULL;
    OSStatus st;
    *in_band = 0;
    if (c->id == AV_CODEC_ID_AV1 || c->id == AV_CODEC_ID_VP9) {
        const CFStringRef box = c->id == AV_CODEC_ID_AV1 ? CFSTR("av1C") : CFSTR("vpcC");
        CFDataRef cfg = codec_box(c);
        CFDictionaryRef atoms = CFDictionaryCreate(NULL, (const void **)&box, (const void **)&cfg, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *k[] = { kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms };
        CFDictionaryRef ext = CFDictionaryCreate(NULL, k, (const void **)&atoms, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        st = CMVideoFormatDescriptionCreate(NULL, subtype, c->w, c->h, ext, &fd);
        CFRelease(ext); CFRelease(atoms); CFRelease(cfg);
        if (st) { fprintf(stderr, "CMVideoFormatDescriptionCreate %s -> %d\n", c->id == AV_CODEC_ID_AV1 ? "av01" : "vp09", (int)st); return NULL; }
        return fd;
    }
    if (!c->annexb) {
        const CFStringRef box = c->id == AV_CODEC_ID_HEVC ? CFSTR("hvcC") : CFSTR("avcC");
        CFDataRef cfg = CFDataCreate(NULL, c->extradata, c->extradata_size);
        CFDictionaryRef atoms = CFDictionaryCreate(NULL, (const void **)&box, (const void **)&cfg, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *k[] = { kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms };
        CFDictionaryRef ext = CFDictionaryCreate(NULL, k, (const void **)&atoms, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        st = CMVideoFormatDescriptionCreate(NULL, subtype, c->w, c->h, ext, &fd);
        CFRelease(ext); CFRelease(atoms); CFRelease(cfg);
        if (st) { fprintf(stderr, "CMVideoFormatDescriptionCreate '%.4s' from the container's %s -> %d\n", (char *)&(uint32_t){ __builtin_bswap32(subtype) },
                          c->id == AV_CODEC_ID_HEVC ? "hvcC" : "avcC", (int)st); return NULL; }
        *in_band = 1;   // whatever the container carries in band stays there
        return fd;
    }
    // Every distinct parameter set of the clip, in stream order (avc1/hvc1 need them all in the description).
    const uint8_t *ps[MAX_PS]; size_t psn[MAX_PS]; int nps = 0, types[MAX_PS], ids[MAX_PS];
    for (int i = 0; i < c->n; i++) {
        nal x[MAX_NAL];
        const int k = split_nals(c->s[i].d, c->s[i].n, x, MAX_NAL);
        for (int j = 0; j < k; j++) {
            const int t = nal_type(c->id, &x[j]);
            if (!is_param_set(c->id, t)) continue;
            int seen = 0;
            for (int q = 0; q < nps; q++) if (psn[q] == x[j].n && !memcmp(ps[q], x[j].p, x[j].n)) seen = 1;
            if (seen) continue;
            const int id = bsv_nal_ps_id(c->id == AV_CODEC_ID_HEVC, x[j].p, x[j].n);
            for (int q = 0; q < nps; q++) if (types[q] == t && ids[q] == id) {
                // Two different sets of one type and id: avc1/hvc1 cannot carry a redefinition.
                if (subtype == 'avc1' || subtype == 'hvc1') {
                    fprintf(stderr, "clip carries two different parameter sets of NAL type %d: no %s description for it (use the in-band subtype)\n",
                            t, subtype == 'avc1' ? "avc1" : "hvc1");
                    return NULL;
                }
            }
            if (nps == MAX_PS) { fprintf(stderr, "more than %d parameter sets\n", MAX_PS); return NULL; }
            types[nps] = t; ids[nps] = id; ps[nps] = x[j].p; psn[nps++] = x[j].n;
        }
    }
    if (c->id == AV_CODEC_ID_HEVC) st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, (size_t)nps, ps, psn, 4, NULL, &fd);
    else st = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, (size_t)nps, ps, psn, 4, &fd);
    if (st) { fprintf(stderr, "CMVideoFormatDescriptionCreateFrom%sParameterSets (%d sets) -> %d\n", c->id == AV_CODEC_ID_HEVC ? "HEVC" : "H264", nps, (int)st); return NULL; }
    if (subtype == 'avc3' || subtype == 'hev1') {
        // Same description, in-band subtype: CoreMedia's helpers only make avc1/hvc1.
        CMVideoFormatDescriptionRef fd2 = NULL;
        const CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
        st = CMVideoFormatDescriptionCreate(NULL, subtype, dim.width, dim.height, CMFormatDescriptionGetExtensions(fd), &fd2);
        CFRelease(fd);
        if (st) { fprintf(stderr, "CMVideoFormatDescriptionCreate %s -> %d\n", subtype == 'avc3' ? "avc3" : "hev1", (int)st); return NULL; }
        fd = fd2; *in_band = 1;
    }
    return fd;
}

// AV1-ISOBMFF 2.4: a sample is a temporal unit without its temporal delimiter OBUs (IVF keeps them).
static uint8_t *av1_sample(const sample *s, size_t *out_n)
{
    uint8_t *o = malloc(s->n ? s->n : 1); size_t at = 0;
    for (size_t i = 0; i < s->n;) {
        const uint8_t h = s->d[i];
        size_t hl = 1 + ((h >> 2) & 1), len = 0;
        if (!((h >> 1) & 1)) { memcpy(o + at, s->d + i, s->n - i); at += s->n - i; break; }   // no size: rest of the unit
        int k = 0; uint64_t v = 0;
        for (; k < 8 && i + hl + (size_t)k < s->n; k++) { const uint8_t b = s->d[i + hl + (size_t)k]; v |= (uint64_t)(b & 0x7f) << (7 * k); if (!(b & 0x80)) { k++; break; } }
        len = hl + (size_t)k + (size_t)v;
        if (len > s->n - i) len = s->n - i;
        if (((h >> 3) & 15) != 2) { memcpy(o + at, s->d + i, len); at += len; }   // OBU_TEMPORAL_DELIMITER
        i += len;
    }
    *out_n = at;
    return o;
}

// ---- one decode -----------------------------------------------------------------------------------------------------

typedef struct {
    pthread_mutex_t lock;
    FILE *out;
    int emitted, pictures, dropped, errors;
    struct AVSHA *sha;
    uint8_t *buf; size_t cap;
    uint32_t ids[4096]; int nids;       // IOSurface IDs of the pictures, in callback order (#428 ring check)
    // --hold N: the newest N pictures stay retained, as a player keeps frames queued for display, so the decoder's
    // pool cycles at least N + 1 surfaces (#428: QuickTime's 4K pool is deeper than the 8 imports V5 used to keep).
    CVPixelBufferRef held[64]; int hold, hold_at;
    // #428: each held picture's MD5 at its callback, compared with its content when it is released (a surface the
    // decoder or the pool wrote again while the player held it shows a different picture).
    uint8_t held_md5[64][16]; int held_checked, held_changed;
    // The pictures' samples and presentation times (us) in callback order, compared with the decoder's `picture pts`.
    int cb_sample[4096]; long long cb_pts[4096];
    // --seek: the clip's n samples, then again from sample seek_from (a sync sample) with ResetDecoderBeforeDecoding,
    // as a player seeks back or loops. A second-pass sample gives its first-pass picture or is dropped (a RASL
    // picture whose references are gone); any other picture was decoded from references of the old position.
    int seek_n, seek_from, seek_same, seek_dropped, seek_bad;
    uint8_t first_md5[4096][16]; uint8_t first_has[4096];
    // #696: the pictures' mastering display and light level attachments (hex), and pictures whose value differs from
    // the first picture's (or that have none after a picture had one).
    char mdcv[64], cll[16]; int n_mdcv, n_cll, hdr_differ;
} sink;

static int cmp_u32(const void *a, const void *b);

// Distinct IOSurface IDs among the pictures.
static int distinct_surfaces(const sink *k)
{
    uint32_t v[4096];
    memcpy(v, k->ids, sizeof v[0] * (size_t)k->nids);
    qsort(v, (size_t)k->nids, sizeof v[0], cmp_u32);
    int d = 0;
    for (int i = 0; i < k->nids; i++) d += !i || v[i] != v[i - 1];
    return d;
}

// #428 V2: the decoder's picture ring, read back from its `picture ring` lines (the run sets BSVDEC_VT_RING=1).
enum { RING_MAX = 4096 };
static struct { unsigned long long entry, emit; uint32_t surface; } g_ring[RING_MAX];
static int g_ring_n, g_ring_bad;
static struct { unsigned sample; long long pts; int has; } g_pts[RING_MAX];
static int g_pts_n;
static unsigned g_ring_of;
// The session's idle and end lines (the decoder's tally) and its exit note, with the pictures each states.
static int g_idle_lines, g_end_lines, g_exit_notes;
static unsigned g_idle_pictures, g_end_pictures;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;   // the idle timer logs from its own thread

static void ring_line(const char *b)
{
    const char *t;
    unsigned np = 0;
    if ((t = strstr(b, " idle in ")) || (t = strstr(b, " ends in "))) {
        const char *q = strstr(t, " samples, ");
        if (!q || sscanf(q, " samples, %u pictures", &np) != 1) { g_ring_bad++; return; }
        if (t[1] == 'i') { g_idle_lines++; g_idle_pictures = np; } else { g_end_lines++; g_end_pictures = np; }
        return;
    }
    if (strstr(b, " before process exit")) { g_exit_notes++; return; }
    const char *p = strstr(b, " picture pts ");
    if (p) {
        unsigned lo, hi, of; int used = 0;
        if (sscanf(p, " picture pts %u-%u of %u:%n", &lo, &hi, &of, &used) != 3 || !used || lo != (unsigned)g_pts_n || hi < lo || of <= hi) { g_ring_bad++; return; }
        for (p += used; *p == ' ';) {
            unsigned smp; long long pts = 0; int k = 0, has = 1;
            if (sscanf(p, " %u,%lld%n", &smp, &pts, &k) != 2 || !k) {
                k = 0; has = 0;
                if (sscanf(p, " %u,-%n", &smp, &k) != 1 || !k) { g_ring_bad++; return; }
            }
            if (g_pts_n == RING_MAX) { g_ring_bad++; return; }
            g_pts[g_pts_n].sample = smp; g_pts[g_pts_n].pts = pts; g_pts[g_pts_n].has = has; g_pts_n++;
            p += k;
        }
        return;
    }
    p = strstr(b, " picture ring ");
    if (!p) return;
    unsigned lo, hi, of; unsigned long long base; int used = 0;
    if (sscanf(p, " picture ring %u-%u of %u base=%llu:%n", &lo, &hi, &of, &base, &used) != 4 || !used) { g_ring_bad++; return; }
    // Each picture is written once, in order: a line starts where the last one ended.
    if (lo != (unsigned)g_ring_n || hi < lo || of <= hi) { g_ring_bad++; return; }
    g_ring_of = of;
    for (p += used; *p == ' ';) {
        unsigned long long off, d; unsigned id; int k = 0;
        if (sscanf(p, " %llu,%llu,%u%n", &off, &d, &id, &k) != 3 || !k || g_ring_n == RING_MAX) { g_ring_bad++; return; }
        g_ring[g_ring_n].entry = base + off; g_ring[g_ring_n].emit = base + off + d; g_ring[g_ring_n].surface = id; g_ring_n++;
        p += k;
    }
}

static void ring_log(const char *fmt, ...)
{
    char b[1024];
    va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    pthread_mutex_lock(&g_log_lock);
    fprintf(stderr, "  %s\n", b);
    ring_line(b);
    pthread_mutex_unlock(&g_log_lock);
}

static int cmp_u32(const void *a, const void *b) { const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }

// The ring lines hold every picture once, oldest first, each with the IOSurface the player received, in emit order
// (the decoder writes them out each time its ring fills; the temporal mode reorders the callbacks: there the IDs are
// compared as a multiset).
static int ring_check(const sink *k, int temporal)
{
    const int kept = k->nids;
    if (g_ring_bad || g_ring_of != (unsigned)k->nids || g_ring_n != kept) {
        fprintf(stderr, "picture ring: %d entries of %u (%d unreadable) for %d pictures\n", g_ring_n, g_ring_of, g_ring_bad, k->nids);
        return 1;
    }
    uint32_t a[RING_MAX], b[RING_MAX];
    for (int i = 0; i < kept; i++) {
        a[i] = g_ring[i].surface; b[i] = k->ids[k->nids - kept + i];
        if (!a[i] || (i && g_ring[i].entry < g_ring[i - 1].emit)) {
            fprintf(stderr, "picture ring %d: surface %u, entry %llu before the previous emit %llu\n", i, a[i], g_ring[i].entry,
                    i ? g_ring[i - 1].emit : 0ull);
            return 1;
        }
    }
    if (temporal) { qsort(a, (size_t)kept, sizeof *a, cmp_u32); qsort(b, (size_t)kept, sizeof *b, cmp_u32); }
    for (int i = 0; i < kept; i++)
        if (a[i] != b[i]) { fprintf(stderr, "picture ring %d: surface %u, the player got %u\n", i, a[i], b[i]); return 1; }
    // #428 run W: the decoder states each picture's sample and presentation time. It emits in decode order: samples
    // strictly increase, and (outside temporal mode, where VideoToolbox reorders the callbacks) the player got the
    // same samples with the same times in the same order; in temporal mode each sample's time matches its callback's.
    if (g_pts_n != kept) { fprintf(stderr, "picture pts: %d entries for %d pictures\n", g_pts_n, kept); return 1; }
    for (int i = 0; i < kept; i++) {
        if (!g_pts[i].has || (i && g_pts[i].sample <= g_pts[i - 1].sample)) {
            fprintf(stderr, "picture pts %d: sample %u after sample %u (time %s)\n", i, g_pts[i].sample, i ? g_pts[i - 1].sample : 0, g_pts[i].has ? "given" : "missing");
            return 1;
        }
        int j = i;
        if (temporal) for (j = 0; j < kept && k->cb_sample[j] != (int)g_pts[i].sample; j++) {}
        if (j == kept || k->cb_sample[j] != (int)g_pts[i].sample || k->cb_pts[j] != g_pts[i].pts) {
            fprintf(stderr, "picture pts %d: decoder sample %u at %lld us, the player got sample %d at %lld us\n", i, g_pts[i].sample, g_pts[i].pts,
                    j < kept ? k->cb_sample[j] : -1, j < kept ? k->cb_pts[j] : -1);
            return 1;
        }
    }
    return 0;
}

static void fourcc(uint32_t c, char o[5]) { for (int i = 0; i < 4; i++) { const char ch = (char)(c >> (24 - 8 * i)); o[i] = ch >= 32 && ch < 127 ? ch : '?'; } o[4] = 0; }

// The canonical layout bsv-dec hashes: planar, tightly packed; 8-bit samples as bytes, 10-bit as little-endian 16-bit
// values (the value is in the high 10 bits of x420/xf20 samples).
static int canonical(CVPixelBufferRef pb, sink *k, size_t *size, const char **layout)
{
    const OSType pf = CVPixelBufferGetPixelFormatType(pb);
    const int ten = pf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange || pf == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
    if (!ten && pf != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange && pf != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) return -1;
    const int w = (int)CVPixelBufferGetWidth(pb), h = (int)CVPixelBufferGetHeight(pb), cw = (w + 1) / 2, ch = (h + 1) / 2;
    const size_t bps = ten ? 2 : 1, need = bps * ((size_t)w * h + 2 * (size_t)cw * ch);
    if (need > k->cap) { free(k->buf); k->buf = malloc(need); k->cap = need; }
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly)) return -1;
    const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    if (!ten) {
        uint8_t *oy = k->buf, *ou = oy + (size_t)w * h, *ov = ou + (size_t)cw * ch;
        for (int r = 0; r < h; r++) memcpy(oy + (size_t)r * w, y + (size_t)r * ys, (size_t)w);
        for (int r = 0; r < ch; r++) for (int x = 0; x < cw; x++) { ou[(size_t)r * cw + x] = uv[(size_t)r * uvs + 2 * x]; ov[(size_t)r * cw + x] = uv[(size_t)r * uvs + 2 * x + 1]; }
    } else {
        uint16_t *oy = (uint16_t *)k->buf, *ou = oy + (size_t)w * h, *ov = ou + (size_t)cw * ch;
        for (int r = 0; r < h; r++) { const uint16_t *s = (const uint16_t *)(y + (size_t)r * ys); for (int x = 0; x < w; x++) oy[(size_t)r * w + x] = s[x] >> 6; }
        for (int r = 0; r < ch; r++) {
            const uint16_t *s = (const uint16_t *)(uv + (size_t)r * uvs);
            for (int x = 0; x < cw; x++) { ou[(size_t)r * cw + x] = s[2 * x] >> 6; ov[(size_t)r * cw + x] = s[2 * x + 1] >> 6; }
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    *size = need; *layout = ten ? "yuv420p10le" : "yuv420p";
    return 0;
}

// A held picture goes back: its content now must be the picture it was at its callback (under k->lock).
static void held_release(sink *k, int at)
{
    size_t size = 0; const char *layout = "?"; uint8_t md5[16];
    if (!canonical(k->held[at], k, &size, &layout)) {
        av_md5_sum(md5, k->buf, size);
        k->held_checked++;
        if (memcmp(md5, k->held_md5[at], 16)) k->held_changed++;
    }
    CVPixelBufferRelease(k->held[at]); k->held[at] = NULL;
}

static void hdr_seen(sink *k, CVImageBufferRef ib, CFStringRef key, char *first, size_t cap, int *n)
{
    CFTypeRef v = CVBufferCopyAttachment(ib, key, NULL);
    char h[64] = "";
    if (v && CFGetTypeID(v) == CFDataGetTypeID() && (size_t)CFDataGetLength(v) * 2 < sizeof h)
        for (CFIndex i = 0; i < CFDataGetLength(v); i++) snprintf(h + 2 * i, 3, "%02x", CFDataGetBytePtr(v)[i]);
    else if (v) snprintf(h, sizeof h, "not-data");
    if (v) CFRelease(v);
    if (!*h) { if (*first) k->hdr_differ++; return; }
    if (!*first) snprintf(first, cap, "%s", h);
    if (strcmp(first, h)) k->hdr_differ++; else (*n)++;
}

static void on_output(void *ref, void *src, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef ib, CMTime pts, CMTime dur)
{
    (void)dur;
    sink *k = ref;
    pthread_mutex_lock(&k->lock);
    const int e = k->emitted++;
    const long idx = (long)(intptr_t)src;
    const long long rank = CMTIME_IS_VALID(pts) ? (long long)pts.value : -1;
    if (st || !ib) {
        // After the reset Apple's decoders give a leading picture whose references are gone back as
        // kVTVideoDecoderReferenceMissingErr with kVTDecodeInfo_FrameDropped: a drop, not an error.
        const int leading = k->seek_n && idx >= k->seek_n && (!st || (st == kVTVideoDecoderReferenceMissingErr && (fl & kVTDecodeInfo_FrameDropped)));
        if (st && !leading) k->errors++; else k->dropped++;
        if (leading) k->seek_dropped++;
        fprintf(k->out, "%d %ld %lld %s status %d flags 0x%x\n", e, idx, rank, st ? "error" : "dropped", (int)st, (unsigned)fl);
    } else {
        size_t size = 0; const char *layout = "?";
        char pf[5]; fourcc(CVPixelBufferGetPixelFormatType(ib), pf);
        if (canonical(ib, k, &size, &layout)) {
            k->errors++;
            fprintf(k->out, "%d %ld %lld error layout '%s' not read here flags 0x%x\n", e, idx, rank, pf, (unsigned)fl);
        } else {
            uint8_t md5[16], sh[32]; char m[33], s[65];
            av_md5_sum(md5, k->buf, size);
            av_sha_init(k->sha, 256); av_sha_update(k->sha, k->buf, size); av_sha_final(k->sha, sh);
            for (int i = 0; i < 16; i++) snprintf(m + 2 * i, 3, "%02x", md5[i]);
            for (int i = 0; i < 32; i++) snprintf(s + 2 * i, 3, "%02x", sh[i]);
            k->pictures++;
            hdr_seen(k, ib, kCVImageBufferMasteringDisplayColorVolumeKey, k->mdcv, sizeof k->mdcv, &k->n_mdcv);
            hdr_seen(k, ib, kCVImageBufferContentLightLevelInfoKey, k->cll, sizeof k->cll, &k->n_cll);
            IOSurfaceRef io = CVPixelBufferGetIOSurface(ib);
            if (k->nids < (int)(sizeof k->ids / sizeof k->ids[0])) {
                k->cb_sample[k->nids] = (int)idx;
                k->cb_pts[k->nids] = CMTIME_IS_NUMERIC(pts) ? CMTimeConvertScale(pts, 1000000, kCMTimeRoundingMethod_Default).value : -1;
                k->ids[k->nids++] = io ? IOSurfaceGetID(io) : 0;
            }
            if (k->seek_n) {
                const long at = idx < k->seek_n ? idx : k->seek_from + idx - k->seek_n;
                if (idx < k->seek_n && at < 4096) { memcpy(k->first_md5[at], md5, 16); k->first_has[at] = 1; }
                else if (at < 4096 && k->first_has[at] && !memcmp(k->first_md5[at], md5, 16)) k->seek_same++;
                else {
                    k->seek_bad++;
                    fprintf(stderr, "seek: sample %ld (clip sample %ld) after the reset is not its first-pass picture\n", idx, at);
                }
            }
            if (k->hold) {
                if (k->held[k->hold_at]) held_release(k, k->hold_at);
                k->held[k->hold_at] = CVPixelBufferRetain(ib);
                memcpy(k->held_md5[k->hold_at], md5, 16);
                k->hold_at = (k->hold_at + 1) % k->hold;
            }
            fprintf(k->out, "%d %ld %lld picture %s %zux%zu %s %zu 0x%08" PRIx32 " %s %s flags 0x%x\n", e, idx, rank, pf, CVPixelBufferGetWidth(ib),
                    CVPixelBufferGetHeight(ib), layout, size, (uint32_t)av_adler32_update(0, k->buf, size), m, s, (unsigned)fl);
        }
    }
    pthread_mutex_unlock(&k->lock);
}

typedef struct { const char *decoder, *lib, *backend, *icd, *mode, *subtype, *gpu_copies, *end; int hold, seek, container_hdr; } run_opts;

// Request IOSurface-backed images as players do. The decoder and VideoToolbox negotiate the dimensions.
static CFDictionaryRef output_attributes(OSType format)
{
    CFNumberRef npf = CFNumberCreate(NULL, kCFNumberSInt32Type, &format);
    CFDictionaryRef ios = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *keys[] = { kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferIOSurfacePropertiesKey }, *values[] = { npf, ios };
    CFDictionaryRef dest = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(npf); CFRelease(ios);
    return dest;
}

// Submit one access unit with the caller's presentation rank and its decode index. The block owns the malloc buffer
// after creation. VideoToolbox can retain the sample beyond the call in asynchronous mode.
static OSStatus submit_sample(VTDecompressionSessionRef ds, CMVideoFormatDescriptionRef fd, uint8_t *data, size_t size,
                              int64_t rank, int index, int sync, int reset, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info)
{
    if (!data) return kVTAllocationFailedErr;
    CMBlockBufferRef bb = NULL;
    OSStatus st = CMBlockBufferCreateWithMemoryBlock(NULL, data, size, kCFAllocatorMalloc, NULL, 0, size, 0, &bb);
    if (st) { free(data); return st; }
    const CMSampleTimingInfo ti = { CMTimeMake(1, 30), CMTimeMake(rank, 30), CMTimeMake(index, 30) };
    CMSampleBufferRef sb = NULL;
    st = CMSampleBufferCreateReady(NULL, bb, fd, 1, 1, &ti, 1, &size, &sb);
    if (!st) {
        if (reset) CMSetAttachment(sb, kCMSampleBufferAttachmentKey_ResetDecoderBeforeDecoding, kCFBooleanTrue, kCMAttachmentMode_ShouldNotPropagate);
        if (!sync) {
            CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, true);
            if (att && CFArrayGetCount(att)) CFDictionarySetValue((CFMutableDictionaryRef)CFArrayGetValueAtIndex(att, 0), kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
        }
        st = VTDecompressionSessionDecodeFrame(ds, sb, flags, (void *)(intptr_t)index, info);
        CFRelease(sb);
    }
    CFRelease(bb);
    return st;
}

// --container-hdr (#696): the description also carries mastering display (BT.2020 primaries, D65, 4000 / 0.005 cd/m2)
// and light level (2000 / 500) extensions, values the HDR test clip's SEI does not have (P3, 1000 cd/m2; 1000 / 400),
// as a container's mdcv and clli boxes give them.
static const uint8_t CONTAINER_MDCV[24] = { 0x21, 0x34, 0x9b, 0xaa, 0x19, 0x96, 0x08, 0xfc, 0x8a, 0x48, 0x39, 0x08,
                                            0x3d, 0x13, 0x40, 0x42, 0x02, 0x62, 0x5a, 0x00, 0x00, 0x00, 0x00, 0x32 };
static const uint8_t CONTAINER_CLL[4] = { 0x07, 0xd0, 0x01, 0xf4 };
static CMVideoFormatDescriptionRef with_container_hdr(CMVideoFormatDescriptionRef fd)
{
    CFDictionaryRef old = CMFormatDescriptionGetExtensions(fd);
    CFMutableDictionaryRef ext = old ? CFDictionaryCreateMutableCopy(NULL, 0, old)
                                     : CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDataRef m = CFDataCreate(NULL, CONTAINER_MDCV, sizeof CONTAINER_MDCV), l = CFDataCreate(NULL, CONTAINER_CLL, sizeof CONTAINER_CLL);
    CFDictionarySetValue(ext, kCMFormatDescriptionExtension_MasteringDisplayColorVolume, m);
    CFDictionarySetValue(ext, kCMFormatDescriptionExtension_ContentLightLevelInfo, l);
    CFRelease(m); CFRelease(l);
    const CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
    CMVideoFormatDescriptionRef out = NULL;
    const OSStatus st = CMVideoFormatDescriptionCreate(NULL, CMFormatDescriptionGetMediaSubType(fd), dim.width, dim.height, ext, &out);
    CFRelease(ext); CFRelease(fd);
    if (st) fprintf(stderr, "CMVideoFormatDescriptionCreate with the container HDR extensions -> %d\n", (int)st);
    return st ? NULL : out;
}

// --end exit: the session is left live and the process exits, as an app quit with its player open. The decoder's
// exit hook (registered after this one, so it runs first) must have written the end line, the exit note and the
// ring of every picture.
static sink g_sink;
static unsigned g_exit_expect;
static int g_exit_temporal;
static void exit_check(void)
{
    pthread_mutex_lock(&g_log_lock);
    const int bad = g_exit_notes != 1 || g_end_lines != 1 || g_end_pictures != g_exit_expect || ring_check(&g_sink, g_exit_temporal);
    fprintf(stderr, "vtdec_test exit: %d exit notes, %d end lines (%u pictures of %u), %d ring entries%s\n", g_exit_notes, g_end_lines,
            g_end_pictures, g_exit_expect, g_ring_n, bad ? ": FAIL" : "");
    pthread_mutex_unlock(&g_log_lock);
    if (bad) _exit(1);
}

static int run(const run_opts *o, const char *clip_path, const char *out_path)
{
    clip c;
    if (load_clip(clip_path, &c)) return 1;
    uint32_t subtype = 0;
    if (o->subtype && strlen(o->subtype) == 4) subtype = (uint32_t)o->subtype[0] << 24 | (uint32_t)o->subtype[1] << 16 | (uint32_t)o->subtype[2] << 8 | (uint32_t)o->subtype[3];
    const int fits = c.id == AV_CODEC_ID_HEVC ? subtype == 'hvc1' || subtype == 'hev1' : c.id == AV_CODEC_ID_H264 ? subtype == 'avc1' || subtype == 'avc3'
                   : c.id == AV_CODEC_ID_AV1 ? subtype == 'av01' : subtype == 'vp09';
    if (!fits) { fprintf(stderr, "subtype %s does not fit the clip\n", o->subtype); return 2; }
    VTDecodeFrameFlags flags;
    if (!strcmp(o->mode, "sync")) flags = 0;
    else if (!strcmp(o->mode, "async")) flags = kVTDecodeFrame_EnableAsynchronousDecompression;
    else if (!strcmp(o->mode, "temporal")) flags = kVTDecodeFrame_EnableAsynchronousDecompression | kVTDecodeFrame_EnableTemporalProcessing;
    else return usage();

    const bsv_decvt_api *api = NULL;
    const int bsv = !strcmp(o->decoder, "bsv");
    if (bsv) {
        void *h = o->lib ? dlopen(o->lib, RTLD_NOW | RTLD_LOCAL) : NULL;
        if (!h) { fprintf(stderr, "dlopen %s: %s\n", o->lib ? o->lib : "(no --lib)", dlerror()); return 1; }
        const bsv_decvt_api *(*get)(void) = (const bsv_decvt_api *(*)(void))dlsym(h, "BSVDecVT_API");
        if (!get || !(api = get()) || api->version != BSV_DECVT_API_VERSION) { fprintf(stderr, "%s: no BSVDecVT_API version %d\n", o->lib, BSV_DECVT_API_VERSION); return 1; }
        const int backend = !o->backend || !strcmp(o->backend, "sw") ? BSV_DECVT_SW : !strcmp(o->backend, "vulkan") ? BSV_DECVT_VULKAN : -1;
        if (backend < 0) return usage();
        setenv("BSVDEC_VT_RING", "1", 0);   // before the first session: the decoder decides once per process (N: every N)
        if (o->end && !strcmp(o->end, "exit")) atexit(exit_check);   // before reg: runs after the decoder's hook
        const int n = api->reg(backend, o->icd, ring_log);
        if (n != BSV_DECVT_CODECS) { fprintf(stderr, "registered %d of %d codecs\n", n, BSV_DECVT_CODECS); return 1; }
    } else if (strcmp(o->decoder, "apple")) return usage();
    else if (subtype == 'av01' || subtype == 'vp09') VTRegisterSupplementalVideoDecoderIfAvailable(subtype);   // Apple's own, where it has one

    int in_band = 0;
    CMVideoFormatDescriptionRef fd = make_format(&c, subtype, &in_band);
    if (fd && o->container_hdr) fd = with_container_hdr(fd);
    if (!fd) return 1;
    const OSType want = c.ten_bit ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    sink k = { .lock = PTHREAD_MUTEX_INITIALIZER, .sha = av_sha_alloc(), .hold = o->hold };
    if (o->hold < 0 || o->hold > (int)(sizeof k.held / sizeof k.held[0])) return usage();
    const int end_exit = o->end && !strcmp(o->end, "exit"), end_idle = o->end && !strcmp(o->end, "idle");
    if (o->end && !end_exit && !end_idle && strcmp(o->end, "invalidate")) return usage();
    k.out = fopen(out_path, "w");
    if (!k.out) { fprintf(stderr, "cannot write %s\n", out_path); return 1; }
    bsv_decvt_counts c0 = { 0 }, c1 = { 0 };
    bsv_decvt_copies k0 = { 0 }, k1 = { 0 };
    if (api) { api->counts(&c0); api->copies(&k0); }
    const VTDecompressionOutputCallbackRecord cb = { on_output, &k };
    VTDecompressionSessionRef ds = NULL;
    CFDictionaryRef dest = output_attributes(want);
    OSStatus st = VTDecompressionSessionCreate(NULL, fd, NULL, dest, &cb, &ds);
    CFRelease(dest);
    if (st) { fprintf(stderr, "VTDecompressionSessionCreate (%s, %s) -> %d\n", o->decoder, o->subtype, (int)st); return 1; }
    CFBooleanRef hw = NULL;
    VTSessionCopyProperty(ds, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hw);
    fprintf(k.out, "# vtdec_test run decoder %s backend %s mode %s subtype %s in-band-parameter-sets %d samples %d %dx%d %s clip %s\n", o->decoder,
            bsv ? (o->backend ? o->backend : "sw") : "-", o->mode, o->subtype, in_band, c.n, c.w, c.h, c.ten_bit ? "10-bit" : "8-bit", clip_path);
    fprintf(k.out, "# emit sample pts kind ...\n");

    const double t0 = now_ms();
    int submit_errors = 0, async_info = 0;
    // --seek: the second pass starts at the clip's second sync sample (else at 0) and continues the time line, as a
    // player that seeks back to a sync sample or loops does.
    int from = 0;
    if (o->seek) {
        for (int i = 1; i < c.n && !from; i++) if (c.s[i].key) from = i;
        k.seek_n = c.n; k.seek_from = from;
    }
    const int total = o->seek ? 2 * c.n - from : c.n;
    for (int g = 0; g < total && !submit_errors; g++) {
        const int i = g < c.n ? g : from + g - c.n, pass = g >= c.n;
        if (g == c.n) { VTDecompressionSessionFinishDelayedFrames(ds); VTDecompressionSessionWaitForAsynchronousFrames(ds); }
        size_t n = 0;
        uint8_t *d = c.annexb ? to_length_prefixed(&c, &c.s[i], in_band, &n) : c.id == AV_CODEC_ID_AV1 ? av1_sample(&c.s[i], &n)
                   : (n = c.s[i].n, memcpy(malloc(n ? n : 1), c.s[i].d, n));
        VTDecodeInfoFlags info = 0;
        st = submit_sample(ds, fd, d, n, c.s[i].rank + (pass ? c.n : 0), g, c.s[i].key, pass && g == c.n, flags, &info);
        if (info & kVTDecodeInfo_Asynchronous) async_info++;
        if (st) { fprintf(stderr, "sample %d: submit to %s -> %d\n", i, o->decoder, (int)st); submit_errors++; }
    }
    pthread_mutex_lock(&k.lock); const int before_finish = k.emitted; pthread_mutex_unlock(&k.lock);
    const OSStatus fst = VTDecompressionSessionFinishDelayedFrames(ds);
    const OSStatus wst = VTDecompressionSessionWaitForAsynchronousFrames(ds);
    const double wall = now_ms() - t0;
    if (api) { api->counts(&c1); api->copies(&k1); }
    pthread_mutex_lock(&k.lock);
    for (int i = 0; i < k.hold; i++) if (k.held[i]) held_release(&k, i);
    pthread_mutex_unlock(&k.lock);
    int idle_bad = 0;
    if (bsv && end_idle) {
        // Nothing decodes now: within BSV_IDLE_NS (3 s) and a timer tick the decoder writes its idle line and ring.
        for (int w = 0; w < 80; w++) {
            pthread_mutex_lock(&g_log_lock); const int seen = g_idle_lines; pthread_mutex_unlock(&g_log_lock);
            if (seen) break;
            usleep(100000);
        }
        pthread_mutex_lock(&g_log_lock);
        idle_bad = g_idle_lines != 1 || g_idle_pictures != c1.pictures - c0.pictures || g_ring_n != (int)(c1.pictures - c0.pictures);
        fprintf(stderr, "vtdec_test idle: %d idle lines (%u pictures of %u), %d ring entries%s\n", g_idle_lines, g_idle_pictures,
                c1.pictures - c0.pictures, g_ring_n, idle_bad ? ": FAIL" : "");
        pthread_mutex_unlock(&g_log_lock);
    }
    if (!end_exit) { VTDecompressionSessionInvalidate(ds); CFRelease(ds); }
    // Copies per picture written (#441 V5): one number when every picture took the same path, else the total over
    // the pictures.
    const unsigned np = c1.pictures - c0.pictures, ng = k1.gpu_copies - k0.gpu_copies, nc = k1.cpu_copies - k0.cpu_copies;
    char gpu[32], cpu[32];
    if (np && ng % np == 0) snprintf(gpu, sizeof gpu, "%u", ng / np); else snprintf(gpu, sizeof gpu, "%u/%u", ng, np);
    if (np && nc % np == 0) snprintf(cpu, sizeof cpu, "%u", nc / np); else snprintf(cpu, sizeof cpu, "%u/%u", nc, np);
    fprintf(k.out, "# end emitted %d pictures %d dropped %d errors %d submit-errors %d emitted-before-finish %d async-info %d finish %d wait %d"
                   " hardware %s wall_ms %.1f bsv-sessions %u bsv-samples %u bsv-pictures %u bsv-drops %u bsv-errors %u"
                   " gpu-copies %s cpu-copies %s transfers %u imports %u ms-per-sample %.2f surfaces %d held-checked %d held-changed %d"
                   " seek-from %d seek-same %d seek-dropped %d seek-bad %d\n",
            k.emitted, k.pictures, k.dropped, k.errors, submit_errors, before_finish, async_info, (int)fst, (int)wst,
            hw == kCFBooleanTrue ? "yes" : hw ? "no" : "?", wall, c1.sessions - c0.sessions, c1.samples - c0.samples, c1.pictures - c0.pictures,
            c1.drops - c0.drops, c1.errors - c0.errors, bsv ? gpu : "-", bsv ? cpu : "-", k1.transfers - k0.transfers,
            k1.imports - k0.imports, c.n ? wall / c.n : 0.0, distinct_surfaces(&k), k.held_checked, k.held_changed,
            o->seek ? from : -1, k.seek_same, k.seek_dropped, k.seek_bad);
    if (hw) CFRelease(hw);
    fclose(k.out);
    fprintf(stderr, "vtdec_test run %s %s %s: %d emitted, %d pictures, %d dropped, %d errors (%d before FinishDelayedFrames), %.1f ms\n", o->decoder,
            o->subtype, o->mode, k.emitted, k.pictures, k.dropped, k.errors, before_finish, wall);
    if (bsv && c1.sessions == c0.sessions) { fprintf(stderr, "libbsvdec_vt.dylib took no session: VideoToolbox decoded with another decoder\n"); return 1; }
    const int temporal = !strcmp(o->mode, "temporal");
    if (bsv && end_exit) {
        // Checked by exit_check once the decoder's exit hook ran.
        pthread_mutex_lock(&g_log_lock);
        g_sink = k; g_exit_expect = c1.pictures - c0.pictures; g_exit_temporal = temporal;
        const int early = g_end_lines;
        pthread_mutex_unlock(&g_log_lock);
        if (early) { fprintf(stderr, "vtdec_test exit: an end line before the exit\n"); return 1; }
    } else if (bsv && c1.sessions != c0.sessions) {
        pthread_mutex_lock(&g_log_lock);
        const int bad = ring_check(&k, temporal) || g_end_lines != 1 || g_end_pictures != c1.pictures - c0.pictures || idle_bad;
        pthread_mutex_unlock(&g_log_lock);
        if (bad) { fprintf(stderr, "vtdec_test: %d end lines (%u pictures)\n", g_end_lines, g_end_pictures); return 1; }
    }
    fprintf(stderr, "vtdec_test colour: mastering %d of %d pictures %s, light level %d of %d pictures %s, %d differ\n", k.n_mdcv, k.pictures,
            *k.mdcv ? k.mdcv : "none", k.n_cll, k.pictures, *k.cll ? k.cll : "none", k.hdr_differ);
    if (k.held_changed) fprintf(stderr, "vtdec_test hold: %d of %d held pictures changed while held\n", k.held_changed, k.held_checked);
    if (k.seek_bad) fprintf(stderr, "vtdec_test seek: %d pictures after the reset differ from their first pass\n", k.seek_bad);
    return submit_errors || k.errors || fst || wst || k.emitted != total || k.held_changed || k.seek_bad;
}

// ---- check: children and comparison -------------------------------------------------------------------------------

typedef struct { int sample; long long rank; int picture, w, h; char md5[33], sha[65], layout[16]; size_t size; } rec_line;
typedef struct { rec_line *l; int n; char end[512]; } rec;

static int read_rec(const char *path, rec *r)
{
    memset(r, 0, sizeof *r);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[1024]; int cap = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "# end ", 6)) { snprintf(r->end, sizeof r->end, "%s", line + 6); r->end[strcspn(r->end, "\n")] = 0; continue; }
        if (line[0] == '#') continue;
        if (r->n == cap) { cap = cap ? 2 * cap : 256; r->l = realloc(r->l, (size_t)cap * sizeof *r->l); }
        rec_line *x = &r->l[r->n]; memset(x, 0, sizeof *x);
        int e; char kind[16], pf[8]; unsigned adler;
        if (sscanf(line, "%d %d %lld %15s", &e, &x->sample, &x->rank, kind) != 4) continue;
        if (!strcmp(kind, "picture")) {
            if (sscanf(line, "%*d %*d %*d %*s %7s %dx%d %15s %zu 0x%x %32s %64s",
                       pf, &x->w, &x->h, x->layout, &x->size, &adler, x->md5, x->sha) != 8) continue;
            x->picture = 1;
        } else x->picture = strcmp(kind, "dropped") ? -1 : 0;
        r->n++;
    }
    fclose(f);
    return 0;
}

typedef struct { char md5[33], sha[65], layout[16]; size_t size; int w, h; } ref_line;
static int read_ref(const char *path, ref_line **out)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[1024]; int n = 0, cap = 0; ref_line *r = NULL;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        long fr; long long pts; unsigned adler;
        if (n == cap) { cap = cap ? 2 * cap : 256; r = realloc(r, (size_t)cap * sizeof *r); }
        if (sscanf(line, "%ld %lld %d %d %15s %zu 0x%x %32s %64s", &fr, &pts, &r[n].w, &r[n].h,
                   r[n].layout, &r[n].size, &adler, r[n].md5, r[n].sha) != 9 || fr != n) {
            fprintf(stderr, "%s: line for frame %d unreadable\n", path, n); free(r); fclose(f); return -1;
        }
        n++;
    }
    fclose(f);
    *out = r;
    return n;
}

static int spawn_run(const char *self, const char *const *argv)
{
    pid_t pid;
    const int e = posix_spawn(&pid, self, NULL, NULL, (char *const *)argv, environ);
    if (e) { fprintf(stderr, "posix_spawn %s: %s\n", self, strerror(e)); return -1; }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

// Pictures of a record against bsv-dec's: each shown rank exactly once, identical bytes. Returns the number identical;
// *first_diff is the first differing display frame (-1 none), *missing the ranks never emitted.
static int compare_ref(const rec *r, const ref_line *ref, int nref, long long *first_diff, int *missing, int *extra)
{
    int same = 0; *first_diff = -1; *missing = 0; *extra = 0;
    char *seen = calloc((size_t)nref + 1, 1);
    for (int i = 0; i < r->n; i++) {
        const rec_line *x = &r->l[i];
        if (x->picture != 1) continue;
        if (x->rank < 0 || x->rank >= nref || seen[x->rank]) { (*extra)++; continue; }
        seen[x->rank] = 1;
        const ref_line *y = &ref[x->rank];
        if (x->w == y->w && x->h == y->h && x->size == y->size && !strcmp(x->layout, y->layout) &&
            !strcmp(x->md5, y->md5) && !strcmp(x->sha, y->sha)) same++;
        else if (*first_diff < 0 || x->rank < *first_diff) *first_diff = x->rank;
    }
    for (int i = 0; i < nref; i++) if (!seen[i]) (*missing)++;
    free(seen);
    return same;
}

// Emission sequences: same samples in the same order with the same outcome (picture or drop).
static int same_order(const rec *a, const rec *b, int *at)
{
    *at = -1;
    const int n = a->n < b->n ? a->n : b->n;
    for (int i = 0; i < n; i++)
        if (a->l[i].sample != b->l[i].sample || a->l[i].rank != b->l[i].rank || a->l[i].picture != b->l[i].picture) { *at = i; return 0; }
    if (a->n != b->n) { *at = n; return 0; }
    return 1;
}

static int check(const run_opts *o, int no_apple, const char *clip_path, const char *ref_path, const char *outdir)
{
    char self[4096]; uint32_t sz = sizeof self;
    if (_NSGetExecutablePath(self, &sz)) return 1;
    ref_line *ref = NULL;
    const int nref = read_ref(ref_path, &ref);
    if (nref <= 0) { fprintf(stderr, "no reference pictures in %s\n", ref_path); return 1; }
    clip c;
    if (load_clip(clip_path, &c)) return 1;
    const char *subtypes[2]; int nsub = 0;
    if (c.id == AV_CODEC_ID_AV1) subtypes[nsub++] = "av01";
    else if (c.id == AV_CODEC_ID_VP9) subtypes[nsub++] = "vp09";
    else if (!c.annexb) { static char tag[5]; for (int i = 0; i < 4; i++) tag[i] = (char)(c.tag >> (8 * i)); subtypes[nsub++] = tag; }
    else {
        const int hevc = c.id == AV_CODEC_ID_HEVC;
        int ib = 0;
        CMVideoFormatDescriptionRef oob = make_format(&c, hevc ? 'hvc1' : 'avc1', &ib);
        if (oob) { CFRelease(oob); subtypes[nsub++] = hevc ? "hvc1" : "avc1"; }
        else {
            // A clip that redefines a parameter set has only the in-band description, and VideoToolbox on macOS 27 no
            // in-band decoder of its own: its pictures are compared, not its order.
            printf("vtdec_test check: no out-of-band description for this clip; in-band only, pictures compared without Apple's order\n");
            no_apple = 1;
        }
        subtypes[nsub++] = hevc ? "hev1" : "avc3";
    }
    static const char *const modes[] = { "sync", "async", "temporal" };
    mkdir(outdir, 0755);
    const char *base = strrchr(clip_path, '/') ? strrchr(clip_path, '/') + 1 : clip_path;
    int fail = 0;
    printf("vtdec_test check %s: %d samples, %d reference pictures (%s), back end %s\n", base, c.n, nref, ref_path, o->backend ? o->backend : "sw");
    for (int s = 0; s < nsub; s++)
        for (int m = 0; m < 3; m++) {
            char pa[4096], pb[4096];
            snprintf(pa, sizeof pa, "%s/%s.%s.%s.apple.rec", outdir, base, subtypes[s], modes[m]);
            snprintf(pb, sizeof pb, "%s/%s.%s.%s.bsv.rec", outdir, base, subtypes[s], modes[m]);
            const char *aa[] = { self, "run", "--decoder", "apple", "--mode", modes[m], "--subtype", subtypes[s], clip_path, pa, NULL };
            const char *ab[] = { self, "run", "--decoder", "bsv", "--lib", o->lib, "--backend", o->backend ? o->backend : "sw",
                                 "--icd", o->icd ? o->icd : "", "--mode", modes[m], "--subtype", subtypes[s], clip_path, pb, NULL };
            int ea = no_apple ? 0 : spawn_run(self, aa);
            const int eb = spawn_run(self, ab);
            // VideoToolbox on macOS 27 has no avc3/hev1 decoder of its own (VTDecompressionSessionCreate -> -12906,
            // kVTCouldNotFindVideoDecoderErr): the in-band subtype's order is compared with Apple's decode of the
            // same samples under the out-of-band subtype.
            const char *apple_as = subtypes[s];
            int apple_missing = 0;
            if (!no_apple && ea && (c.id == AV_CODEC_ID_AV1 || c.id == AV_CODEC_ID_VP9)) {
                // No decoder of Apple's for the codec in this VideoToolbox (VTDecompressionSessionCreate failed even after
                // VTRegisterSupplementalVideoDecoderIfAvailable): pictures are compared, not the order.
                apple_missing = 1;
            }
            if (!no_apple && ea && s > 0) {
                snprintf(pa, sizeof pa, "%s/%s.%s.%s.apple.rec", outdir, base, subtypes[0], modes[m]);
                apple_as = subtypes[0]; ea = 0;
            }
            rec ra = { 0 }, rb = { 0 };
            const int ha = !no_apple && read_rec(pa, &ra) == 0, hb = read_rec(pb, &rb) == 0;
            long long fd_b = -1, fd_a = -1; int miss_b = 0, ext_b = 0, miss_a = 0, ext_a = 0, at = -1;
            const int same_b = hb ? compare_ref(&rb, ref, nref, &fd_b, &miss_b, &ext_b) : 0;
            const int same_a = ha ? compare_ref(&ra, ref, nref, &fd_a, &miss_a, &ext_a) : 0;
            const int order = ha && hb && same_order(&ra, &rb, &at);
            int pics_b = 0, pics_a = 0;
            for (int i = 0; i < rb.n; i++) pics_b += rb.l[i].picture == 1;
            for (int i = 0; i < ra.n; i++) pics_a += ra.l[i].picture == 1;
            char want[48];
            snprintf(want, sizeof want, " gpu-copies %s ", o->gpu_copies ? o->gpu_copies : "");
            const int copies_ok = !o->gpu_copies || (hb && strstr(rb.end, want));
            const int ok = eb == 0 && hb && same_b == nref && !miss_b && !ext_b && copies_ok
                           && (no_apple || apple_missing || (ea == 0 && order));
            printf("%s %-4s %-8s bsv: exit %d, %d emitted, %d pictures, identical to bsv-dec --sw %d/%d", ok ? "PASS" : "FAIL", subtypes[s], modes[m], eb,
                   rb.n, pics_b, same_b, nref);
            if (fd_b >= 0) printf(" (first differing frame %lld)", fd_b);
            if (miss_b || ext_b) printf(" (%d missing, %d extra)", miss_b, ext_b);
            if (!copies_ok) printf(" (not gpu-copies %s)", o->gpu_copies);
            if (!no_apple) {
                printf("; apple %s: exit %d, %d emitted, %d pictures, identical %d/%d", apple_as, ea, ra.n, pics_a, same_a, nref);
                if (fd_a >= 0) printf(" (first differing frame %lld)", fd_a);
                if (apple_missing) printf("; Apple has no %s decoder here: order not compared", apple_as);
                else if (order) printf("; order == apple %s", apple_as);
                else printf("; order differs from apple %s at emission %d", apple_as, at);
            }
            printf("\n  bsv   %s\n", rb.end);
            if (!no_apple) printf("  apple %s\n", ra.end);
            free(ra.l); free(rb.l);
            fail |= !ok;
        }
    printf("vtdec_test check %s: %s\n", base, fail ? "FAIL" : "pass");
    return fail;
}

// ---- probe: what VideoToolbox reports as hardware decode (WebKit enables AV1, and VP9 beyond its software decoder,
// on VTIsHardwareDecodeSupported), before and after Apple's supplemental decoders and libbsvdec_vt.dylib register.

static void hw_line(const char *when)
{
    static const uint32_t cs[] = { 'avc1', 'hvc1', 'av01', 'vp09' };
    printf("VTIsHardwareDecodeSupported %-34s", when);
    for (size_t i = 0; i < sizeof cs / sizeof cs[0]; i++) { char f[5]; fourcc(cs[i], f); printf(" %s %s", f, VTIsHardwareDecodeSupported(cs[i]) ? "yes" : "no"); }
    printf("\n");
}

static int probe(const char *lib)
{
    hw_line("at start:");
    VTRegisterSupplementalVideoDecoderIfAvailable('av01');
    VTRegisterSupplementalVideoDecoderIfAvailable('vp09');
    hw_line("after Apple's supplemental decoders:");
    void *h = lib ? dlopen(lib, RTLD_NOW | RTLD_LOCAL) : NULL;
    const bsv_decvt_api *(*get)(void) = h ? (const bsv_decvt_api *(*)(void))dlsym(h, "BSVDecVT_API") : NULL;
    const bsv_decvt_api *api = get ? get() : NULL;
    if (!api || api->version != BSV_DECVT_API_VERSION) { fprintf(stderr, "%s: no BSVDecVT_API\n", lib ? lib : "(no --lib)"); return 1; }
    const int n = api->reg(BSV_DECVT_SW, NULL, hlog);
    printf("libbsvdec_vt.dylib registered %d of %d codecs (VTIsHardwareAccelerated true)\n", n, BSV_DECVT_CODECS);
    hw_line("after libbsvdec_vt.dylib:");
    return n != BSV_DECVT_CODECS;
}

// ---- encode: a clip with B-frames from VideoToolbox's own encoder ---------------------------------------------------
// The FATE clips decode in order; this one reorders (AllowFrameReordering), so the harness sees how each decoder
// emits frames whose pictures come out of order. Annex B, parameter sets before every sync sample.

typedef struct { FILE *f; int n, bad; } enc_sink;

static void put_annexb(FILE *f, const uint8_t *p, size_t n) { static const uint8_t sc[4] = { 0, 0, 0, 1 }; fwrite(sc, 1, 4, f); fwrite(p, 1, n, f); }

static void on_encoded(void *ref, void *src, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb)
{
    (void)src; (void)fl;
    enc_sink *e = ref;
    if (st || !sb) { e->bad++; return; }
    CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
    CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    const int sync = !att || !CFArrayGetCount(att) || CFDictionaryGetValue(CFArrayGetValueAtIndex(att, 0), kCMSampleAttachmentKey_NotSync) != kCFBooleanTrue;
    const int hevc = CMFormatDescriptionGetMediaSubType(fd) == kCMVideoCodecType_HEVC;
    if (sync) {
        size_t count = 0, n0 = 0; const uint8_t *p0 = NULL; int hl = 0;   // the HEVC getter wants every out pointer
        const OSStatus cst = hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fd, 0, &p0, &n0, &count, &hl)
                                  : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fd, 0, &p0, &n0, &count, &hl);
        if (cst || !count) { fprintf(stderr, "encoder's format description: parameter sets -> %d (%zu)\n", (int)cst, count); e->bad++; return; }
        for (size_t i = 0; i < count; i++) {
            const uint8_t *p = NULL; size_t n = 0;
            if (hevc) CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fd, i, &p, &n, NULL, NULL);
            else CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fd, i, &p, &n, NULL, NULL);
            put_annexb(e->f, p, n);
        }
    }
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
    size_t len = 0; char *d = NULL;
    if (CMBlockBufferGetDataPointer(bb, 0, NULL, &len, &d) || CMBlockBufferGetDataLength(bb) != len) { e->bad++; return; }
    for (size_t at = 0; at + 4 <= len;) {
        const uint8_t *q = (const uint8_t *)d + at;
        const size_t n = (size_t)q[0] << 24 | (size_t)q[1] << 16 | (size_t)q[2] << 8 | q[3];
        if (at + 4 + n > len) { e->bad++; return; }
        put_annexb(e->f, q + 4, n); at += 4 + n;
    }
    e->n++;
}

// Write Annex B for the standalone software decoder. A streaming profile requests progressive, decode-order input.
static int encode_clip(const char *kind, int frames, const char *out, int w, int h, CFStringRef streaming_profile, int phase)
{
    const int hevc = !strncmp(kind, "hevc", 4), ten = !strcmp(kind, "hevc10"), open_gop = !strcmp(kind, "hevc-open");
    if (!hevc && strcmp(kind, "h264")) return usage();
    enc_sink e = { .f = fopen(out, "wb") };
    if (!e.f) { fprintf(stderr, "cannot write %s\n", out); return 1; }
    VTCompressionSessionRef cs = NULL;
    OSStatus st = VTCompressionSessionCreate(NULL, w, h, hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264, NULL, NULL, NULL, on_encoded, &e, &cs);
    if (st) { fprintf(stderr, "VTCompressionSessionCreate %s -> %d\n", kind, (int)st); fclose(e.f); return 1; }
    if (streaming_profile) {
        st = VTSessionSetProperty(cs, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        if (!st) st = VTSessionSetProperty(cs, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
        if (!st) st = VTSessionSetProperty(cs, kVTCompressionPropertyKey_ProfileLevel, streaming_profile);
        if (st) fprintf(stderr, "VTCompressionSession streaming properties -> %d\n", (int)st);
    } else {
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanTrue);
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_ProfileLevel, ten ? kVTProfileLevel_HEVC_Main10_AutoLevel
                                                                            : hevc ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel);
    }
    // hevc-open: later key frames are CRA pictures whose leading (RASL) pictures reference the GOP before (the --seek
    // check: those must not decode from another position's references).
    if (open_gop) VTSessionSetProperty(cs, kVTCompressionPropertyKey_AllowOpenGOP, kCFBooleanTrue);
    int gop = 24; CFNumberRef ng = CFNumberCreate(NULL, kCFNumberIntType, &gop);
    VTSessionSetProperty(cs, kVTCompressionPropertyKey_MaxKeyFrameInterval, ng); CFRelease(ng);
    const OSType pf = ten ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    for (int i = 0; !st && i < frames; i++) {
        CVPixelBufferRef pb = NULL;
        st = CVPixelBufferCreate(NULL, w, h, pf, NULL, &pb);
        if (st) break;
        st = CVPixelBufferLockBaseAddress(pb, 0);
        if (st) { CVPixelBufferRelease(pb); break; }
        for (int pl = 0; pl < 2; pl++) {
            uint8_t *p = CVPixelBufferGetBaseAddressOfPlane(pb, (size_t)pl);
            const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, (size_t)pl), ph = CVPixelBufferGetHeightOfPlane(pb, (size_t)pl);
            const size_t pw = CVPixelBufferGetWidthOfPlane(pb, (size_t)pl) * (pl ? 2 : 1);
            for (size_t y = 0; y < ph; y++)
                for (size_t x = 0; x < pw; x++) {
                    // A moving gradient and a crossing block exercise inter prediction.
                    const int t = phase + i, bx = (int)x - 7 * t, inblk = (size_t)(bx & 255) < 48 && y < ph / 2;
                    const unsigned v = pl ? 128 + (unsigned)((x + 2 * (size_t)t) & 63) - 32 : (unsigned)(16 + ((x + y + 3 * (size_t)t) & 127) + (inblk ? 80 : 0));
                    if (ten) ((uint16_t *)(p + y * stride))[x] = (uint16_t)((v * 4) << 6);
                    else p[y * stride + x] = (uint8_t)v;
                }
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);
        st = VTCompressionSessionEncodeFrame(cs, pb, CMTimeMake(i, 30), CMTimeMake(1, 30), NULL, NULL, NULL);
        CVPixelBufferRelease(pb);
        if (st) fprintf(stderr, "VTCompressionSessionEncodeFrame %d -> %d\n", i, (int)st);
    }
    if (!st) st = VTCompressionSessionCompleteFrames(cs, kCMTimeInvalid);
    VTCompressionSessionInvalidate(cs); CFRelease(cs);
    if (fclose(e.f)) e.bad++;
    fprintf(stderr, "vtdec_test encode %s: %d of %d frames to %s\n", kind, e.n, frames, out);
    return st || e.bad || e.n != frames;
}

enum { STREAM_FRAMES = 8, STREAM_SEGMENTS = 3, STREAM_PARTS = 4 };
typedef struct {
    clip c;
    CMVideoFormatDescriptionRef fd;
    ref_line *ref;
} stream_segment;

// A player creates avc1 sessions from their out-of-band sets. Each independently encoded segment begins with an
// IDR and supplies its own software oracle, so the replay after a reset has the same expected pictures.
static int stream_prepare(stream_segment *s, const char *decoder, const char *path, const char *sums,
                          CFStringRef profile, int profile_id, int w, int h, int phase)
{
    if (encode_clip("h264", STREAM_FRAMES, path, w, h, profile, phase) || load_clip(path, &s->c)) return 1;
    const clip *c = &s->c;
    if (c->id != AV_CODEC_ID_H264 || !c->annexb || c->profile != profile_id || c->w != w || c->h != h ||
        c->b_pictures || c->n != STREAM_FRAMES || !c->s[0].key) {
        fprintf(stderr, "stream-check: expected %d %dx%d H.264 pictures without B-frames, profile %d\n", STREAM_FRAMES, w, h, profile_id);
        return 1;
    }
    for (int i = 0; i < c->n; i++) if (c->s[i].rank != i) return 1;
    nal first[MAX_NAL];
    const int n = split_nals(c->s[0].d, c->s[0].n, first, MAX_NAL);
    int idr = 0;
    for (int i = 0; i < n; i++) idr |= nal_type(c->id, &first[i]) == 5;
    if (!idr) { fprintf(stderr, "stream-check: segment does not start with an IDR\n"); return 1; }
    int in_band = 0;
    s->fd = make_format(c, 'avc1', &in_band);
    const char *const argv[] = { decoder, "--sw", path, sums, NULL };
    return !s->fd || spawn_run(decoder, argv) || read_ref(sums, &s->ref) != c->n;
}

// VideoToolbox may choose another decoder despite successful session creation. stream_variant checks the BigSurf
// decoder's own session and picture counts, with the public hardware property checked on the Vulkan back end.
static OSStatus stream_session(VTDecompressionSessionRef *ds, CMVideoFormatDescriptionRef fd, sink *k, int backend)
{
    const void *key = backend == BSV_DECVT_SW ? kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder
                                            : kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder;
    const void *yes = kCFBooleanTrue;
    CFDictionaryRef spec = CFDictionaryCreate(NULL, &key, &yes, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef dest = output_attributes(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    const VTDecompressionOutputCallbackRecord cb = { on_output, k };
    OSStatus st = VTDecompressionSessionCreate(NULL, fd, spec, dest, &cb, ds);
    CFRelease(dest); CFRelease(spec);
    if (st) return st;

    const int hint = 4;
    CFNumberRef threads = CFNumberCreate(NULL, kCFNumberIntType, &hint);
    const void *pk[] = { kVTDecompressionPropertyKey_RealTime, kVTDecompressionPropertyKey_ThreadCount }, *pv[] = { kCFBooleanFalse, threads };
    CFDictionaryRef props = CFDictionaryCreate(NULL, pk, pv, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    st = VTSessionSetProperties(*ds, props);
    CFRelease(props);
    if (!st) st = VTSessionSetProperty(*ds, kVTDecompressionPropertyKey_ThreadCount, threads);
    CFRelease(threads);
    CFTypeRef value = NULL;
    if (!st) st = VTSessionCopyProperty(*ds, kVTDecompressionPropertyKey_RealTime, NULL, &value);
    if (!st && value != kCFBooleanFalse) st = kVTVideoDecoderMalfunctionErr;
    if (value) { CFRelease(value); value = NULL; }
    if (!st) st = VTSessionSetProperty(*ds, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
    if (!st) st = VTSessionCopyProperty(*ds, kVTDecompressionPropertyKey_RealTime, NULL, &value);
    if (!st && value != kCFBooleanTrue) st = kVTVideoDecoderMalfunctionErr;
    if (value) { CFRelease(value); value = NULL; }
    if (!st && backend == BSV_DECVT_VULKAN) {
        st = VTSessionCopyProperty(*ds, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &value);
        if (!st && value != kCFBooleanTrue) st = kVTVideoDecoderMalfunctionErr;
        if (value) CFRelease(value);
    }
    return st;
}

// avc1 changes descriptions at the IDRs and recreates the session when avcC changes. avc3 carries the replacement
// sets inside the same session. After both resizes, replay the last segment with a reset on its IDR. Strip SPS/PPS
// from the replay to verify that recovery in a live session can use the parameter sets it already has.
static int stream_variant(const bsv_decvt_api *api, int backend, const char *profile, uint32_t subtype,
                          const stream_segment seg[STREAM_SEGMENTS], const char *out)
{
    const int in_band = subtype == 'avc3';
    char tag[5]; fourcc(subtype, tag);
    CMVideoFormatDescriptionRef avc3 = NULL;
    if (in_band) {
        const OSStatus st = CMVideoFormatDescriptionCreate(NULL, subtype, seg[0].c.w, seg[0].c.h,
                                                          CMFormatDescriptionGetExtensions(seg[0].fd), &avc3);
        if (st) { fprintf(stderr, "stream-check avc3 description -> %d\n", (int)st); return 1; }
    }
    sink k = { .lock = PTHREAD_MUTEX_INITIALIZER, .sha = av_sha_alloc(), .out = fopen(out, "w"), .hold = STREAM_FRAMES };
    int bad = !k.out || !k.sha;
    bsv_decvt_counts before, after;
    api->counts(&before);
    VTDecompressionSessionRef ds = NULL;
    ref_line expected[STREAM_FRAMES * STREAM_PARTS];
    int index = 0, sessions = 0;
    for (int part = 0; !bad && part < STREAM_PARTS; part++) {
        const int reset = part == STREAM_SEGMENTS;
        const stream_segment *s = &seg[reset ? STREAM_SEGMENTS - 1 : part];
        CMVideoFormatDescriptionRef fd = in_band ? avc3 : s->fd;
        if (ds && !VTDecompressionSessionCanAcceptFormatDescription(ds, fd)) {
            VTDecompressionSessionInvalidate(ds); CFRelease(ds); ds = NULL;
        }
        if (!ds) {
            const OSStatus st = stream_session(&ds, fd, &k, backend);
            if (st) { fprintf(stderr, "stream-check %s %s session or properties -> %d\n", profile, tag, (int)st); bad = 1; break; }
            sessions++;
        }
        for (int i = 0; i < s->c.n; i++, index++) {
            size_t n = 0;
            uint8_t *data = to_length_prefixed(&s->c, &s->c.s[i], in_band && !reset, &n);
            expected[index] = s->ref[i];
            VTDecodeInfoFlags info = 0;
            const OSStatus st = submit_sample(ds, fd, data, n, index, index, s->c.s[i].key, reset && !i, 0, &info);
            pthread_mutex_lock(&k.lock);
            bad = st || (info & (kVTDecodeInfo_Asynchronous | kVTDecodeInfo_FrameDropped)) ||
                  k.pictures != index + 1 || k.dropped || k.errors || k.cb_sample[index] != index;
            pthread_mutex_unlock(&k.lock);
            if (bad) {
                fprintf(stderr, "stream-check %s %s sample %d: synchronous picture missing or invalid (status %d flags 0x%x)\n",
                        profile, tag, index, (int)st, (unsigned)info);
                break;
            }
        }
    }
    if (ds) {
        const OSStatus st = VTDecompressionSessionWaitForAsynchronousFrames(ds);
        bad |= st != noErr;
        VTDecompressionSessionInvalidate(ds); CFRelease(ds);
    }
    if (avc3) CFRelease(avc3);
    for (int i = 0; i < k.hold; i++) if (k.held[i]) held_release(&k, i);
    if (k.out) fclose(k.out);
    free(k.buf); av_free(k.sha); pthread_mutex_destroy(&k.lock);
    api->counts(&after);
    rec record = { 0 };
    long long first_diff = -1; int missing = 0, extra = 0;
    int same = 0;
    if (!bad && !read_rec(out, &record)) same = compare_ref(&record, expected, index, &first_diff, &missing, &extra);
    free(record.l);
    const int total = STREAM_FRAMES * STREAM_PARTS;
    bad |= sessions != (in_band ? 1 : STREAM_SEGMENTS) || after.sessions - before.sessions != (unsigned)sessions ||
           after.samples - before.samples != (unsigned)total || after.pictures - before.pictures != (unsigned)total ||
           after.errors != before.errors || after.drops != before.drops || k.emitted != total || k.dropped || k.errors ||
           k.held_checked != total || k.held_changed || same != total || missing || extra;
    fprintf(stderr, "stream-check %s %s: RealTime=true, %d sessions, %d pictures, %d errors, %d drops, %d/%d bit-exact%s\n",
            profile, tag, sessions, k.pictures, k.errors, k.dropped, same, total, bad ? " FAIL" : "");
    if (first_diff >= 0) fprintf(stderr, "stream-check: first picture mismatch at %lld\n", first_diff);
    return bad;
}

// The CLI builds short sources and comparison records in one disposable directory. bsv-dec is the standalone
// decoder built beside the registered library, and reports geometry plus the hashes of each picture's planes.
static int stream_check(const run_opts *o)
{
    const int backend = !o->backend || !strcmp(o->backend, "sw") ? BSV_DECVT_SW : !strcmp(o->backend, "vulkan") ? BSV_DECVT_VULKAN : -1;
    if (backend < 0 || (backend == BSV_DECVT_VULKAN && !o->icd)) return usage();
    char decoder[PATH_MAX];
    if (!realpath(o->lib, decoder)) { fprintf(stderr, "%s: %s\n", o->lib, strerror(errno)); return 1; }
    void *h = dlopen(decoder, RTLD_NOW | RTLD_LOCAL);
    const bsv_decvt_api *(*get)(void) = h ? (const bsv_decvt_api *(*)(void))dlsym(h, "BSVDecVT_API") : NULL;
    const bsv_decvt_api *api = get ? get() : NULL;
    if (!api || api->version != BSV_DECVT_API_VERSION || api->reg(backend, o->icd, hlog) != BSV_DECVT_CODECS) {
        fprintf(stderr, "stream-check: registration failed for %s\n", decoder); return 1;
    }
    if (!VTIsHardwareDecodeSupported(kCMVideoCodecType_H264)) { fprintf(stderr, "stream-check: H.264 hardware availability is false\n"); return 1; }
    char *leaf = strrchr(decoder, '/') + 1;
    const size_t avail = sizeof decoder - (size_t)(leaf - decoder);
    if (strlcpy(leaf, "bsv-dec", avail) >= avail || access(decoder, X_OK)) {
        fprintf(stderr, "stream-check: missing executable bsv-dec beside %s\n", o->lib); return 1;
    }
    char dir[] = "/tmp/vtdec-stream.XXXXXX";
    if (!mkdtemp(dir)) { perror("stream-check mkdtemp"); return 1; }
    char path[64], sums[64], out[64];
    snprintf(path, sizeof path, "%s/clip.h264", dir);
    snprintf(sums, sizeof sums, "%s/reference.sums", dir);
    snprintf(out, sizeof out, "%s/vt.rec", dir);
    const struct { CFStringRef vt; int id; const char *name; } profiles[] = {
        { kVTProfileLevel_H264_ConstrainedBaseline_AutoLevel, AV_PROFILE_H264_CONSTRAINED_BASELINE, "Constrained Baseline" },
        { kVTProfileLevel_H264_Main_AutoLevel, AV_PROFILE_H264_MAIN, "Main" },
    };
    const int w[] = { 640, 1280, 640 }, hgt[] = { 360, 720, 360 };
    int bad = 0;
    for (size_t p = 0; p < sizeof profiles / sizeof profiles[0]; p++) {
        stream_segment seg[STREAM_SEGMENTS] = { 0 };
        int prep = 0;
        for (int i = 0; !prep && i < STREAM_SEGMENTS; i++)
            prep = stream_prepare(&seg[i], decoder, path, sums, profiles[p].vt, profiles[p].id, w[i], hgt[i], 16 * i);
        bad |= prep;
        if (!prep) {
            bad |= stream_variant(api, backend, profiles[p].name, 'avc1', seg, out);
            bad |= stream_variant(api, backend, profiles[p].name, 'avc3', seg, out);
        }
        for (int i = 0; i < STREAM_SEGMENTS; i++) {
            if (seg[i].fd) CFRelease(seg[i].fd);
            for (int j = 0; j < seg[i].c.n; j++) free(seg[i].c.s[j].d);
            free(seg[i].c.s); free(seg[i].c.extradata); free(seg[i].ref);
        }
    }
    unlink(out); unlink(sums); unlink(path); rmdir(dir);
    return bad;
}

int main(int argc, char **argv)
{
    if (argc < 2) return usage();
    if (!strcmp(argv[1], "encode")) return argc == 5 ? encode_clip(argv[2], atoi(argv[3]), argv[4], 320, 240, NULL, 0) : usage();
    if (!strcmp(argv[1], "probe")) return argc == 4 && !strcmp(argv[2], "--lib") ? probe(argv[3]) : usage();
    run_opts o = { .decoder = NULL };
    int no_apple = 0, i = 2;
    for (; i < argc && !strncmp(argv[i], "--", 2); i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--no-apple")) { no_apple = 1; continue; }
        if (!strcmp(a, "--seek")) { o.seek = 1; continue; }
        if (!strcmp(a, "--container-hdr")) { o.container_hdr = 1; continue; }
        if (!v) return usage();
        if (!strcmp(a, "--decoder")) o.decoder = v;
        else if (!strcmp(a, "--lib")) o.lib = v;
        else if (!strcmp(a, "--backend")) o.backend = v;
        else if (!strcmp(a, "--icd")) o.icd = *v ? v : NULL;
        else if (!strcmp(a, "--mode")) o.mode = v;
        else if (!strcmp(a, "--subtype")) o.subtype = v;
        else if (!strcmp(a, "--gpu-copies")) o.gpu_copies = v;
        else if (!strcmp(a, "--end")) o.end = v;
        else if (!strcmp(a, "--hold")) o.hold = atoi(v);
        else return usage();
        i++;
    }
    av_log_set_level(AV_LOG_ERROR);
    if (!strcmp(argv[1], "run") && argc - i == 2 && o.decoder && o.mode && o.subtype) return run(&o, argv[i], argv[i + 1]);
    if (!strcmp(argv[1], "check") && argc - i == 3 && o.lib) return check(&o, no_apple, argv[i], argv[i + 1], argv[i + 2]);
    if (!strcmp(argv[1], "stream-check") && argc == i && o.lib) return stream_check(&o);
    return usage();
}
