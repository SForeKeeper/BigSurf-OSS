// libbsvdec_vt.dylib (#112 stage V3): a VideoToolbox decoder
// (VTVideoDecoderClass) for H.264 (avc1, avc3), HEVC (hvc1, hev1), AV1 (av01) and VP9 (vp09), registered in-process
// at VTRating 1000. It
// decodes with libavcodec, on the media engine through FFmpeg's Vulkan Video hwaccel on Mesa ANV (back end vulkan,
// the device bsv-dec --vk opens: dec/bsv_vk.c) or with libavcodec's software decoder (back end sw, as bsv-dec --sw).
//
// Frames go back in decode-call order, each with its own sample's picture, as Apple's decoders emit them (vtdec_test
// measured avd.avc and avd.hevc on macOS 27: decode order in synchronous, asynchronous and temporal-processing
// sessions; the client reorders by presentation time). The picture of a sample is the buffer libavcodec allocates
// while decoding it, caught in get_buffer2; it is complete when send_packet and the drain that follows have consumed
// the sample (single-threaded decode; the Vulkan download waits for the decode's semaphore). libavcodec's own
// display-order output is drained and dropped. In FFmpeg 9.0, h264_select_output_frame still uses the SPS's reorder
// depth with AV_CODEC_FLAG_LOW_DELAY. The captured picture keeps VideoToolbox output independent of that queue.
// A sample libavcodec consumes without making a picture goes back with kVTDecodeInfo_FrameDropped. The wrapper holds
// no pictures for finishDelayedFrames. A sample marked kCMSampleBufferAttachmentKey_ResetDecoderBeforeDecoding
// (a player's first sample after a seek, a loop or a flush) flushes libavcodec first, as Apple's decoders reset there.
//
// Output: the session's pool, with attributes this decoder states (VTDecoderSessionSetPixelBufferAttributes): 420v
// or 420f for 8-bit, x420 or xf20 for 10-bit (P010 layout, value in the high bits), IOSurface-backed. VideoToolbox
// converts when the client asked for something else. The vulkan back end copies the picture into the pool buffer's
// IOSurface with one GPU copy into a kept import of the whole surface (bsv_surfcopy.c, #441 V5: ANV's decode target
// can only be its own Tile4 DPB image, so a copy stays); when the device, the surface layout or the import does not
// allow that (bsv_surfplan.c), or BSVDEC_VT_COPY=transfer is set, it downloads with av_hwframe_transfer_data and
// VK_EXT_external_memory_host as in V3 (FFmpeg uses a staging buffer for a plane it cannot import). The sw back end
// interleaves libavcodec's planar picture into it on the CPU. BSVDecVT_API's copies() counts each kind.
//
// A session the decoder cannot take (another profile or chroma format, no Vulkan device) is declined in
// startSession with kVTVideoDecoderUnsupportedDataFormatErr and VideoToolbox picks its own decoder (V0, X4).
//
// Each session logs its own totals (samples, pictures, dropped, errors, GPU and CPU copies, ms per sample and how
// much of it went to the copy, its GPU wait and the emit) at its 1st, 60th and 300th picture, then every
// BSV_TALLY_EVERY pictures, and when it ends: in VTDecoderXPCService (the wallpaper, QuickTime Player, Safari's GPU
// process) that line is the only readout, since BSVDecVT_API's counts() serve the process that registered the decoder.
//
// A session ends with VideoToolbox's invalidate, or with finalize when the decoder object is released without one.
// An app that quits with its player still open (QuickTime Player quit by name, runs P, T, Z1) calls neither: the
// process exits with the session live. So the end line is also written at exit (an atexit hook over the live
// sessions, which never waits for a lock), and a session that has decoded nothing for BSV_IDLE_NS (paused, at the end
// of its clip, its window closed while the player keeps it) writes an `idle` line with its totals so far.
//
// #428 / #118 V2: while bigsurf-present-trace=1 is in the boot arguments (or BSVDEC_VT_RING=1, the host tests), each
// session keeps its newest BSV_RING pictures (mach ticks at decodeFrame entry and after the emit returned, the
// picture's IOSurface ID) in a ring made at startSession, written as `picture ring` lines with every idle and end line
// and whenever BSV_RING pictures were added since the last ones (BSVDEC_VT_RING=N: every N), so each picture is
// written once.
#include "bsv_dec_vt.h"
#include "bsv_nal.h"
#include "bsv_picture.h"
#include "bsv_vt_spi.h"
#include "../dec/bsv_vk.h"
#include "bsv_surfcopy.h"

#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>

static bsv_decvt_log_fn g_log;
static int g_backend = -1;
static char g_icd[1024];
static pthread_mutex_t g_dev_lock = PTHREAD_MUTEX_INITIALIZER;
static AVBufferRef *g_dev;              // one Vulkan device per process, made by the first session
static int g_dev_tried;
static _Atomic unsigned g_sessions, g_refused, g_samples, g_pictures, g_drops, g_errors, g_ids;
static _Atomic unsigned g_gpu_copies, g_cpu_copies, g_transfers, g_imports;
static int g_direct = 1;                // the V5 copy first (BSVDEC_VT_COPY=transfer: the V3 transfer only)

static void fourcc(uint32_t c, char out[5])
{
    for (int i = 0; i < 4; i++) { const char ch = (char)(c >> (24 - 8 * i)); out[i] = ch >= 32 && ch < 127 ? ch : '?'; }
    out[4] = 0;
}

typedef struct dec {
    pthread_mutex_t lock;
    uint32_t codec;
    unsigned id;
    int hevc, kind;                     // kind: K_H264, K_HEVC, K_AV1, K_VP9
    BSVDecoderSession session;
    CFDataRef config;                   // the avcC / hvcC the session was started with
    AVCodecContext *av;
    AVPacket *pkt;
    AVFrame *frm, *cur;
    int ncur;                           // pictures libavcodec allocated while decoding the current sample
    int real_time;                      // client hint and corresponding H.264 codec flag, under lock
    OSType pf;                          // the pool's attributes, set when the first picture's layout is known
    int pw, ph;
    uint8_t *buf; size_t cap;
    int64_t next;
    bsv_ps ps;                          // parameter sets seen (description, then in band): the conformance window
    int len_size;                       // sample NAL length size from the configuration box
    int x0, y0;                         // the current picture's window offset in luma samples
    int window_said, field_said;
    bsv_surfcopy *sc;                   // the V5 copy, made by the first Vulkan picture
    int sc_off, copy_said;              // sc_off: this device cannot take it; copy_said: the output path was logged
    // This session's totals (the globals above sum every session in the process); gpu and cpu under lock.
    _Atomic unsigned n_samples, n_pictures, n_drops, n_errors;
    unsigned n_gpu, n_cpu;
    _Atomic uint64_t busy_ns;           // time inside decodeFrame, emit included
    _Atomic uint64_t copy_ns, emit_ns;  // of busy_ns: to_pixel_buffer (the copy and its wait), the emit
    _Atomic uint64_t pool_ns, lock_ns;  // of copy_ns: pool_for and CVPixelBufferPoolCreatePixelBuffer; the base address
                                        // lock and unlock
    _Atomic uint64_t last_ns;           // CLOCK_UPTIME_RAW when the last decodeFrame returned
    int tally_said;                     // the end line was logged
    unsigned idle_said;                 // samples at the last idle line (under lock)
    CFDictionaryRef colour;             // the format description's colour extensions, attached to every picture
    int colour_said;                    // the attached colour was logged
    CFDataRef sei_mdcv, sei_cll;        // the stream's last mastering display / light level SEI (#696), as kCVImageBuffer values
    int dest_said;                      // the client's destination formats were logged
    unsigned resets;                    // samples with ResetDecoderBeforeDecoding (under lock)
    VTDecodeFrameFlags last_flags;
    struct bsv_ring *ring;              // the V2 picture ring (NULL: not traced)
    _Atomic unsigned ring_n;            // pictures put in the ring since the session started
    unsigned ring_said;                 // pictures already written as `picture ring` lines (under lock)
    struct dec *live_next;              // the live-session list (g_live_lock)
    int live;
} dec;

// One emitted picture: entry and emit are mach ticks, surface its IOSurface ID (0: no IOSurface), sample the
// session's decode-call index of its sample (0 for the first decodeFrame, dropped samples counted), pts_us the
// sample's presentation time in microseconds (INT64_MIN: none).
enum { BSV_RING = 1024, BSV_RING_PER_LINE = 12 };
typedef struct bsv_ring { struct { uint64_t entry, emit; int64_t pts_us; uint32_t surface, sample; } e[BSV_RING]; } bsv_ring;

// 0: no ring; else the ring is written out each time this many pictures were added (BSV_RING; BSVDEC_VT_RING=N
// with 2 <= N <= BSV_RING: every N, which the host tests use to reach the full-ring path with short clips).
static unsigned ring_wanted(void)
{
    static int on = -1;
    if (on < 0) {
        const char *env = getenv("BSVDEC_VT_RING");
        char args[4097] = { 0 }; size_t n = sizeof args - 1;
        const long every = env ? strtol(env, NULL, 10) : 0;
        on = every >= 2 && every <= BSV_RING ? (int)every
           : (every == 1 || (sysctlbyname("kern.bootargs", args, &n, NULL, 0) == 0 && strstr(args, "bigsurf-present-trace=1") != NULL))
           ? BSV_RING : 0;
    }
    return (unsigned)on;
}

// The pictures added since the last ring lines (at most the BSV_RING kept), oldest first: `picture ring` lines of
// BSV_RING_PER_LINE pictures, each <entry - base>,<emit - entry>,<surface> with base the line's first entry tick, each
// followed by a `picture pts` line for the same pictures, each <sample>,<pts_us> (#428 run W: whether a picture ever
// leaves out of decode order, and in what presentation order the client receives them; pts_us is - without a
// presentation time). The ring line keeps its three fields: tools/frame-budget.py reads it. Under s->lock, from
// finalize, or at exit.
static void ring_dump(dec *s)
{
    if (!s->ring) return;
    const unsigned n = atomic_load_explicit(&s->ring_n, memory_order_acquire);
    const unsigned from = n - s->ring_said > BSV_RING ? n - BSV_RING : s->ring_said;
    s->ring_said = n;
    for (unsigned at = from; at < n; at += BSV_RING_PER_LINE) {
        char line[400]; size_t o = 0;
        const unsigned end = at + BSV_RING_PER_LINE < n ? at + BSV_RING_PER_LINE : n;
        const uint64_t base = s->ring->e[at % BSV_RING].entry;
        for (unsigned i = at; i < end && o < sizeof line; i++) {
            const typeof(s->ring->e[0]) *r = &s->ring->e[i % BSV_RING];
            o += (size_t)snprintf(line + o, sizeof line - o, " %llu,%llu,%u", (unsigned long long)(r->entry - base),
                                  (unsigned long long)(r->emit - r->entry), r->surface);
        }
        g_log("bsvdec_vt: decoder %u pid %d picture ring %u-%u of %u base=%llu:%s", s->id, getpid(), at, end - 1, n,
              (unsigned long long)base, line);
        o = 0;
        for (unsigned i = at; i < end && o < sizeof line; i++) {
            const typeof(s->ring->e[0]) *r = &s->ring->e[i % BSV_RING];
            if (r->pts_us == INT64_MIN) o += (size_t)snprintf(line + o, sizeof line - o, " %u,-", r->sample);
            else o += (size_t)snprintf(line + o, sizeof line - o, " %u,%lld", r->sample, (long long)r->pts_us);
        }
        g_log("bsvdec_vt: decoder %u pid %d picture pts %u-%u of %u:%s", s->id, getpid(), at, end - 1, n, line);
    }
}

// A count line at the 1st, 60th and 300th picture, then every 1800 (30 s at 60 frames per second).
enum { BSV_TALLY_EVERY = 1800 };
static int tally_due(unsigned n) { return n == 1 || n == 60 || n == 300 || (n && n % BSV_TALLY_EVERY == 0); }

enum { K_H264, K_HEVC, K_AV1, K_VP9 };
static const char *const box_name[] = { "avcC", "hvcC", "av1C", "vpcC" };

static dec *state(CMBaseObjectRef o) { return *(dec **)CMBaseObjectGetDerivedStorage(o); }

static void gpu_copy(dec *s) { atomic_fetch_add(&g_gpu_copies, 1); s->n_gpu++; }
static void cpu_copy(dec *s) { atomic_fetch_add(&g_cpu_copies, 1); s->n_cpu++; }

// when: "first picture", "running", "idle" or "ends". Per sample, of the ms per sample: to_pixel_buffer ("copy": the
// pool buffer, the GPU copy or the transfer, and their waits), of that the wait for the GPU copy's fence (the decode
// and the copy on the GPU), and VTDecoderSessionEmitDecodedFrame (the client's output callback, and VideoToolbox's
// own conversion when the client asked for another format); the rest is parsing, libavcodec and the decode submit.
// Then the copy split per sample: the pool buffer (pool_for, CVPixelBufferPoolCreatePixelBuffer), the base
// address lock and unlock, the V5 import (lookup and new imports, with how many imports were made and how many were
// released because the pool let their surface go), the V5 recording and submit; copy less these and the GPU wait is
// the plan and the V3 transfer when it was taken.
static void tally(dec *s, const char *when)
{
    char cc[5]; fourcc(s->codec, cc);
    const unsigned n = atomic_load(&s->n_samples);
    const double per = n ? 1e6 * n : 1.0;
    bsv_surfcopy_time ct;
    bsv_surfcopy_times(s->sc, &ct);
    // One line, so the plugin's log keeps the copy split wherever it keeps the tally (an ends or idle line is never
    // dropped, NVMTLDevice.m nvmtl_vtdec_log); parsers read up to "ms per sample" (frame-budget.py VIDEO_TALLY).
    g_log("bsvdec_vt: decoder %u %s %s in %s pid %d: %u samples, %u pictures, %u dropped, %u errors, %u GPU copies, %u CPU copies, %.2f ms per sample"
          " (copy %.2f, GPU wait %.2f, emit %.2f); copy split: pool %.2f, lock %.2f, import %.2f (%u imports, %u released), submit %.2f",
          s->id, cc, when, getprogname(), getpid(), n, atomic_load(&s->n_pictures), atomic_load(&s->n_drops), atomic_load(&s->n_errors),
          s->n_gpu, s->n_cpu, (double)atomic_load(&s->busy_ns) / per, (double)atomic_load(&s->copy_ns) / per,
          (double)ct.wait_ns / per, (double)atomic_load(&s->emit_ns) / per, (double)atomic_load(&s->pool_ns) / per,
          (double)atomic_load(&s->lock_ns) / per, (double)ct.import_ns / per, ct.imports, ct.released, (double)ct.submit_ns / per);
}

// ---- sessions nobody ends -----------------------------------------------------------------------------------------
// Started sessions not yet invalidated or finalized. Lock order: s->lock, then g_live_lock; the idle timer and the
// exit hook, which take g_live_lock first, only try s->lock.
static pthread_mutex_t g_live_lock = PTHREAD_MUTEX_INITIALIZER;
static dec *g_live;
static dispatch_source_t g_idle_timer;
static int g_idle_on;
#define BSV_IDLE_NS (3ull * NSEC_PER_SEC)

static void idle_tick(void *ctx)
{
    (void)ctx;
    if (pthread_mutex_trylock(&g_live_lock)) return;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (dec *s = g_live; s; s = s->live_next) {
        const unsigned n = atomic_load(&s->n_samples);
        const uint64_t last = atomic_load(&s->last_ns);
        if (!n || !last || last > now || now - last < BSV_IDLE_NS || pthread_mutex_trylock(&s->lock)) continue;
        if (s->session && !s->tally_said && s->idle_said != n) { s->idle_said = n; tally(s, "idle"); ring_dump(s); }
        pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_unlock(&g_live_lock);
}

static void live_add(dec *s)
{
    pthread_mutex_lock(&g_live_lock);
    if (!s->live) { s->live = 1; s->live_next = g_live; g_live = s; }
    if (!g_idle_timer && (g_idle_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0)))) {
        dispatch_source_set_timer(g_idle_timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 2);
        dispatch_source_set_event_handler_f(g_idle_timer, idle_tick);
    }
    if (g_idle_timer && !g_idle_on) { g_idle_on = 1; dispatch_resume(g_idle_timer); }
    pthread_mutex_unlock(&g_live_lock);
}

// The timer runs only while a session is live.
static void live_remove(dec *s)
{
    pthread_mutex_lock(&g_live_lock);
    if (s->live)
        for (dec **p = &g_live; *p; p = &(*p)->live_next)
            if (*p == s) { *p = s->live_next; break; }
    s->live = 0; s->live_next = NULL;
    if (!g_live && g_idle_on) { g_idle_on = 0; dispatch_suspend(g_idle_timer); }
    pthread_mutex_unlock(&g_live_lock);
}

// exit() with sessions live (the app quit with its player open): their end lines. Never waits: a lock another
// thread holds (a decode in flight) is skipped and the counters, which are atomics, are read without it.
static void at_exit(void)
{
    if (pthread_mutex_trylock(&g_live_lock)) return;
    for (dec *s = g_live; s; s = s->live_next) {
        const int locked = !pthread_mutex_trylock(&s->lock);
        if (s->session && !s->tally_said) {
            s->tally_said = 1;
            g_log("bsvdec_vt: decoder %u session live before process exit%s", s->id, locked ? "" : " (a decode in flight)");
            tally(s, "ends"); ring_dump(s);
        }
        if (locked) pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_unlock(&g_live_lock);
}

// ---- base object --------------------------------------------------------------------------------------------------

static void close_codec(dec *s)
{
    avcodec_free_context(&s->av);
    av_packet_free(&s->pkt);
    av_frame_free(&s->frm);
    av_frame_free(&s->cur);
    bsv_surfcopy_free(&s->sc);
}

static OSStatus b_invalidate(CMBaseObjectRef o)
{
    dec *s = state(o);
    if (!s) return noErr;
    live_remove(s);                     // first: the exit hook no longer reaches it while the codec is closed
    pthread_mutex_lock(&s->lock);
    if (s->session && !s->tally_said) { s->tally_said = 1; tally(s, "ends"); ring_dump(s); }
    close_codec(s);
    s->session = NULL;
    pthread_mutex_unlock(&s->lock);
    return noErr;
}

static void b_finalize(CMBaseObjectRef o)
{
    dec *s = state(o);
    if (!s) return;
    live_remove(s);
    if (s->session && !s->tally_said) { s->tally_said = 1; tally(s, "ends"); ring_dump(s); }   // released without an invalidate
    close_codec(s);
    free(s->ring);
    if (s->config) CFRelease(s->config);
    if (s->colour) CFRelease(s->colour);
    if (s->sei_mdcv) CFRelease(s->sei_mdcv);
    if (s->sei_cll) CFRelease(s->sei_cll);
    free(s->buf);
    pthread_mutex_destroy(&s->lock);
    free(s);
    *(dec **)CMBaseObjectGetDerivedStorage(o) = NULL;
}

static CFStringRef b_desc(CMBaseObjectRef o)
{
    (void)o;
    return CFStringCreateWithCString(NULL, g_backend == BSV_DECVT_VULKAN ? "BigSurf video decoder (media engine)" : "BigSurf video decoder (software)",
                                     kCFStringEncodingUTF8);
}

static OSStatus b_copyProperty(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef al, void *out)
{
    if (!out || !key) return kVTParameterErr;
    CFTypeRef *value = out;
    if (CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
        *value = CFRetain(g_backend == BSV_DECVT_VULKAN ? kCFBooleanTrue : kCFBooleanFalse);
        return noErr;
    }
    if (CFEqual(key, kVTDecompressionPropertyKey_RealTime)) {
        dec *s = state(o);
        pthread_mutex_lock(&s->lock);
        *value = CFRetain(s->real_time ? kCFBooleanTrue : kCFBooleanFalse);
        pthread_mutex_unlock(&s->lock);
        return noErr;
    }
    if (CFEqual(key, kVTDecompressionPropertyKey_ThreadCount)) {
        const int threads = 1;
        *value = CFNumberCreate(al, kCFNumberIntType, &threads);
        return *value ? noErr : kVTAllocationFailedErr;
    }
    *value = NULL;
    return -12783;                              // kCMBaseObjectError_ValueNotAvailable
}

// VideoToolbox may set the hint before startSession or while the session is decoding.
static OSStatus b_setProperty(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
    if (!key) return kVTParameterErr;
    // ThreadCount is advisory. Frame threading would leave the captured picture incomplete at emit.
    if (CFEqual(key, kVTDecompressionPropertyKey_ThreadCount)) return noErr;
    if (!CFEqual(key, kVTDecompressionPropertyKey_RealTime)) return noErr;
    if (value && CFGetTypeID(value) != CFBooleanGetTypeID()) return kVTParameterErr;
    dec *s = state(o);
    pthread_mutex_lock(&s->lock);
    s->real_time = value != kCFBooleanFalse;   // VideoToolbox treats NULL as true.
    if (s->av && s->kind == K_H264) {
        if (s->real_time) s->av->flags |= AV_CODEC_FLAG_LOW_DELAY;
        else s->av->flags &= ~AV_CODEC_FLAG_LOW_DELAY;
    }
    pthread_mutex_unlock(&s->lock);
    return noErr;
}

// ---- session ------------------------------------------------------------------------------------------------------

// HEVC allocates the current picture first (hevc_frame_start -> ff_hevc_set_new_ref) and then any missing reference
// (ff_hevc_frame_rps -> generate_missing_ref); H.264 allocates frame-num-gap pictures first (h264_field_start) and the
// current picture last. The sample's own picture is therefore HEVC's first allocation and H.264's last.
static int catch_buffer(AVCodecContext *c, AVFrame *f, int flags)
{
    const int r = avcodec_default_get_buffer2(c, f, flags);
    dec *s = c->opaque;
    if (r >= 0 && s->kind <= K_HEVC && (!s->ncur || !s->hevc)) {
        av_frame_unref(s->cur);
        if (av_frame_ref(s->cur, f) < 0) return AVERROR(ENOMEM);
    }
    if (r >= 0) s->ncur++;
    return r;
}

static CFDataRef config_box(CMVideoFormatDescriptionRef fd, int kind)
{
    CFDictionaryRef atoms = CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return NULL;
    CFStringRef key = CFStringCreateWithCString(NULL, box_name[kind], kCFStringEncodingASCII);
    CFDataRef cfg = CFDictionaryGetValue(atoms, key);
    CFRelease(key);
    return cfg && CFGetTypeID(cfg) == CFDataGetTypeID() ? cfg : NULL;
}

// What the media engine decodes through ANV (and the sw back end mirrors): H.264 8-bit 4:2:0 profiles, HEVC Main and
// Main 10 4:2:0. Anything else is declined so Apple's decoder takes it.
//
// H.264 with frame_mbs_only_flag 0 (field pictures, MBAFF) is declined too. Fields usually come one per sample, and
// for those Apple's decoder emits one picture per sample, its own field exact and the other field's rows
// interpolated (vtdec_test on CVFI1_SVA_C, macOS 27): libavcodec decodes the two fields into one frame, which would
// need that interpolation written here to give the same output, or emission order unlike Apple's.
//
// AV1 (av1C, AV1-ISOBMFF 2.3.3): Main profile, 8 or 10 bits, 4:2:0, as ANV decodes. VP9 (vpcC, VP-Codec-ISOBMFF
// 2.2): profile 0 8-bit or profile 2 10-bit, 4:2:0.
static const char *unsupported(CFDataRef cfg, int kind, const bsv_ps *ps)
{
    const uint8_t *b = CFDataGetBytePtr(cfg);
    const CFIndex n = CFDataGetLength(cfg);
    if (kind == K_AV1) {
        if (n < 4 || b[0] != 0x81) return "av1C unreadable";
        const int profile = b[1] >> 5, twelve = (b[2] >> 5) & 1, mono = (b[2] >> 4) & 1, ssx = (b[2] >> 3) & 1, ssy = (b[2] >> 2) & 1;
        return profile == 0 && !twelve && !mono && ssx && ssy ? NULL : "AV1 other than Main 4:2:0 8 or 10 bits";
    }
    if (kind == K_VP9) {
        if (n < 12 || b[0] != 1) return "vpcC unreadable";
        const int profile = b[4], depth = b[6] >> 4, chroma = (b[6] >> 1) & 7;
        return ((profile == 0 && depth == 8) || (profile == 2 && depth == 10)) && chroma <= 1 ? NULL
             : "VP9 other than profile 0 8-bit or profile 2 10-bit 4:2:0";
    }
    if (kind == K_H264) {
        if (n < 7 || b[0] != 1) return "avcC unreadable";
        const uint8_t p = b[1];
        if (p != 66 && p != 77 && p != 88 && p != 100) return "H.264 profile other than Baseline, Main, Extended, High";
        for (int i = 0; i < 32; i++)
            if (ps->sps[i].valid && !ps->sps[i].frame_mbs_only) return "H.264 with field or MBAFF coding (frame_mbs_only_flag 0)";
        return NULL;
    }
    if (n < 23 || b[0] != 1) return "hvcC unreadable";
    const int profile = b[1] & 0x1f, chroma = b[16] & 3, luma = (b[17] & 7) + 8, chr = (b[18] & 7) + 8;
    if (chroma != 1) return "HEVC chroma format other than 4:2:0";
    if (luma != chr || (luma != 8 && luma != 10)) return "HEVC bit depth other than 8 or 10";
    return profile == 1 || profile == 2 || profile == 3 ? NULL : "HEVC profile other than Main, Main 10, Main Still Picture";
}

static AVBufferRef *vulkan_device(void)
{
    pthread_mutex_lock(&g_dev_lock);
    if (!g_dev_tried) {
        g_dev_tried = 1;
        g_dev = g_icd[0] ? bsv_vk_device(g_icd, 1, g_log) : NULL;
        if (!g_icd[0]) g_log("bsvdec_vt: vulkan back end without an ICD path");
    }
    AVBufferRef *r = g_dev ? av_buffer_ref(g_dev) : NULL;
    pthread_mutex_unlock(&g_dev_lock);
    return r;
}

// Colour (#582). Core Animation reads a picture's colour space from its attachments (CVImageBufferCreateColorSpace-
// FromAttachments), so a PQ or HLG picture without them is shown as SDR. Apple's decoders attach them; so does this
// one: the format description's colour extensions (each kCMFormatDescriptionExtension_ colour key is the
// kCVImageBuffer key of the same name), and for primaries, transfer function and matrix the description lacks, the
// picture's own VUI code points (H.273, as libavcodec reports them).
static CFDictionaryRef colour_of(CMVideoFormatDescriptionRef fd)
{
    const CFStringRef keys[] = { kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey, kCVImageBufferYCbCrMatrixKey,
                                 kCVImageBufferMasteringDisplayColorVolumeKey, kCVImageBufferContentLightLevelInfoKey,
                                 kCVImageBufferAmbientViewingEnvironmentKey,
                                 kCVImageBufferChromaLocationTopFieldKey, kCVImageBufferChromaLocationBottomFieldKey, kCVImageBufferGammaLevelKey };
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (size_t i = 0; d && i < sizeof keys / sizeof keys[0]; i++) {
        CFPropertyListRef v = CMFormatDescriptionGetExtension(fd, keys[i]);
        if (v) CFDictionarySetValue(d, keys[i], v);
    }
    if (d && !CFDictionaryGetCount(d)) { CFRelease(d); d = NULL; }
    return d;
}

static const char *cstr(CFTypeRef v, char *buf, size_t n)
{
    if (!v) return "none";
    if (CFGetTypeID(v) != CFStringGetTypeID()) return "set";
    return CFStringGetCString(v, buf, (CFIndex)n, kCFStringEncodingUTF8) ? buf : "?";
}

// Mastering display colour volume and content light level the description lacks (#696): libavcodec gives the
// stream's SEI (H.264/H.265 D.2.28 and D.2.35, AV1 metadata OBUs) as frame side data, on the pictures of the access
// unit that carried it (hevcdec.c keeps it for two pictures), so the last value seen is kept for every later picture,
// as the SEI persists in the stream. The kCVImageBuffer values are the SEI payloads, big-endian: primaries in the
// SEI's G, B, R order in 0.00002 units, white point, then max and min luminance in 0.0001 cd/m2 (24 bytes); MaxCLL
// and MaxFALL in cd/m2 (4 bytes). side data has the primaries in R, G, B order (h2645_sei.c mapping {2, 0, 1}).
static void put16(uint8_t *p, int64_t v) { v = v < 0 ? 0 : v > 0xffff ? 0xffff : v; p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, int64_t v)
{
    v = v < 0 ? 0 : v > 0xffffffffLL ? 0xffffffffLL : v;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static int64_t in_units(AVRational q, int64_t per) { return q.den > 0 ? av_rescale(q.num, per, q.den) : 0; }

static int keep_sei(CFDataRef *slot, const uint8_t *b, size_t n)
{
    if (*slot && (size_t)CFDataGetLength(*slot) == n && !memcmp(CFDataGetBytePtr(*slot), b, n)) return 0;
    CFDataRef d = CFDataCreate(NULL, b, (CFIndex)n);
    if (!d) return 0;
    if (*slot) CFRelease(*slot);
    *slot = d;
    return 1;
}

static int sei_colour(dec *s, const AVFrame *f)
{
    int changed = 0;
    const AVFrameSideData *sd = av_frame_get_side_data(f, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
    if (sd && sd->size >= sizeof(AVMasteringDisplayMetadata)) {
        const AVMasteringDisplayMetadata *m = (const AVMasteringDisplayMetadata *)sd->data;
        if (m->has_primaries && m->has_luminance) {
            uint8_t b[24];
            static const int sei_order[3] = { 1, 2, 0 };   // G, B, R from side data's R, G, B
            for (int i = 0; i < 3; i++) {
                put16(b + 4 * i, in_units(m->display_primaries[sei_order[i]][0], 50000));
                put16(b + 4 * i + 2, in_units(m->display_primaries[sei_order[i]][1], 50000));
            }
            put16(b + 12, in_units(m->white_point[0], 50000)); put16(b + 14, in_units(m->white_point[1], 50000));
            put32(b + 16, in_units(m->max_luminance, 10000)); put32(b + 20, in_units(m->min_luminance, 10000));
            changed |= keep_sei(&s->sei_mdcv, b, sizeof b);
        }
    }
    sd = av_frame_get_side_data(f, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
    if (sd && sd->size >= sizeof(AVContentLightMetadata)) {
        const AVContentLightMetadata *c = (const AVContentLightMetadata *)sd->data;
        uint8_t b[4];
        put16(b, c->MaxCLL); put16(b + 2, c->MaxFALL);
        changed |= keep_sei(&s->sei_cll, b, sizeof b);
    }
    return changed;
}

static unsigned be(CFDataRef d, int at, int n)
{
    const uint8_t *p = CFDataGetBytePtr(d) + at;
    return n == 2 ? (unsigned)p[0] << 8 | p[1] : (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3];
}

static void attach_colour(dec *s, CVPixelBufferRef pb, const AVFrame *f)
{
    if (s->colour) CVBufferSetAttachments(pb, s->colour, kCVAttachmentMode_ShouldPropagate);
    if (sei_colour(s, f)) s->colour_said = 0;   // log again when the stream's values arrive or change
    const int sei_m = s->sei_mdcv && !(s->colour && CFDictionaryContainsKey(s->colour, kCVImageBufferMasteringDisplayColorVolumeKey));
    const int sei_l = s->sei_cll && !(s->colour && CFDictionaryContainsKey(s->colour, kCVImageBufferContentLightLevelInfoKey));
    if (sei_m) CVBufferSetAttachment(pb, kCVImageBufferMasteringDisplayColorVolumeKey, s->sei_mdcv, kCVAttachmentMode_ShouldPropagate);
    if (sei_l) CVBufferSetAttachment(pb, kCVImageBufferContentLightLevelInfoKey, s->sei_cll, kCVAttachmentMode_ShouldPropagate);
    const CFStringRef vui[3] = { s->colour && CFDictionaryContainsKey(s->colour, kCVImageBufferColorPrimariesKey) ? NULL
                                     : CVColorPrimariesGetStringForIntegerCodePoint((int)f->color_primaries),
                                 s->colour && CFDictionaryContainsKey(s->colour, kCVImageBufferTransferFunctionKey) ? NULL
                                     : CVTransferFunctionGetStringForIntegerCodePoint((int)f->color_trc),
                                 s->colour && CFDictionaryContainsKey(s->colour, kCVImageBufferYCbCrMatrixKey) ? NULL
                                     : CVYCbCrMatrixGetStringForIntegerCodePoint((int)f->colorspace) };
    const CFStringRef key[3] = { kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey, kCVImageBufferYCbCrMatrixKey };
    for (int i = 0; i < 3; i++) if (vui[i]) CVBufferSetAttachment(pb, key[i], vui[i], kCVAttachmentMode_ShouldPropagate);
    if (s->colour_said) return;
    s->colour_said = 1;
    char p[64], t[64], m[64], hdr[160] = "";
    if (sei_m) snprintf(hdr, sizeof hdr, "; mastering from SEI: max %u.%04u min %u.%04u cd/m2", be(s->sei_mdcv, 16, 4) / 10000,
                        be(s->sei_mdcv, 16, 4) % 10000, be(s->sei_mdcv, 20, 4) / 10000, be(s->sei_mdcv, 20, 4) % 10000);
    if (sei_l) snprintf(hdr + strlen(hdr), sizeof hdr - strlen(hdr), "; light level from SEI: MaxCLL %u MaxFALL %u cd/m2",
                        be(s->sei_cll, 0, 2), be(s->sei_cll, 2, 2));
    CFTypeRef cp = CVBufferCopyAttachment(pb, kCVImageBufferColorPrimariesKey, NULL);
    CFTypeRef tf = CVBufferCopyAttachment(pb, kCVImageBufferTransferFunctionKey, NULL);
    CFTypeRef ym = CVBufferCopyAttachment(pb, kCVImageBufferYCbCrMatrixKey, NULL);
    g_log("bsvdec_vt: decoder %u colour: primaries %s, transfer %s, matrix %s, mastering %s, light level %s (%s)%s", s->id,
          cstr(cp, p, sizeof p), cstr(tf, t, sizeof t), cstr(ym, m, sizeof m),
          sei_m || (s->colour && CFDictionaryContainsKey(s->colour, kCVImageBufferMasteringDisplayColorVolumeKey)) ? "yes" : "no",
          sei_l || (s->colour && CFDictionaryContainsKey(s->colour, kCVImageBufferContentLightLevelInfoKey)) ? "yes" : "no",
          vui[0] || vui[1] || vui[2] ? (s->colour ? "format description and picture VUI" : "picture VUI")
                                     : s->colour ? "format description" : "none", hdr);
    if (cp) CFRelease(cp);
    if (tf) CFRelease(tf);
    if (ym) CFRelease(ym);
}

static OSStatus d_startSession(BSVDecoderRef o, BSVDecoderSession session, CMVideoFormatDescriptionRef fd)
{
    dec *s = state(o);
    char cc[5]; fourcc(s->codec, cc);
    const CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
    CFDataRef cfg = config_box(fd, s->kind);
    memset(&s->ps, 0, sizeof s->ps);
    s->ps.hevc = s->hevc;
    const char *no = !cfg ? "no configuration box in the format description"
                   : s->kind <= K_HEVC && bsv_nal_config(&s->ps, CFDataGetBytePtr(cfg), (size_t)CFDataGetLength(cfg), &s->len_size)
                   ? "avcC/hvcC parameter sets unreadable" : unsupported(cfg, s->kind, &s->ps);
    if (!no && (dim.width < 16 || dim.height < 16 || dim.width > 8192 || dim.height > 8192)) no = "picture size out of range";
    AVBufferRef *dev = NULL;
    if (!no && g_backend == BSV_DECVT_VULKAN && !(dev = vulkan_device())) no = "no Vulkan device";
    if (no) {
        atomic_fetch_add(&g_refused, 1);
        g_log("bsvdec_vt: decoder %u declines %s %dx%d in %s: %s", s->id, cc, (int)dim.width, (int)dim.height, getprogname(), no);
        return kVTVideoDecoderUnsupportedDataFormatErr;
    }
    pthread_mutex_lock(&s->lock);
    OSStatus res = noErr;
    // AV1: libdav1d in software; libavcodec's own decoder, which decodes only through a hwaccel, on the GPU.
    const AVCodec *codec = s->kind == K_AV1 ? avcodec_find_decoder_by_name(g_backend == BSV_DECVT_VULKAN ? "av1" : "libdav1d")
                         : avcodec_find_decoder(s->kind == K_VP9 ? AV_CODEC_ID_VP9 : s->hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
    if (!codec || !(s->av = avcodec_alloc_context3(codec)) || !(s->pkt = av_packet_alloc()) || !(s->frm = av_frame_alloc()) || !(s->cur = av_frame_alloc())) {
        res = kVTAllocationFailedErr; goto out;
    }
    const size_t n = s->kind == K_VP9 ? 0 : (size_t)CFDataGetLength(cfg);   // vpcC is not codec extradata
    s->av->extradata = av_mallocz(n + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!s->av->extradata) { res = kVTAllocationFailedErr; goto out; }
    memcpy(s->av->extradata, CFDataGetBytePtr(cfg), n);
    s->av->extradata_size = (int)n;
    s->av->width = dim.width; s->av->height = dim.height;
    s->av->thread_count = 1;           // the sample's picture must be complete when its decode call returns
    if (s->kind == K_AV1) s->av->flags |= AV_CODEC_FLAG_LOW_DELAY;   // libdav1d: max_frame_delay 1
    if (s->kind == K_H264 && s->real_time) s->av->flags |= AV_CODEC_FLAG_LOW_DELAY;
    s->av->opaque = s;
    s->av->get_buffer2 = catch_buffer;
    s->av->apply_cropping = 0;         // the window is applied here (to_pixel_buffer)
    s->av->flags |= AV_CODEC_FLAG_UNALIGNED;   // keeps the left offset whole (else rounded down for alignment)
    if (dev) { s->av->hw_device_ctx = dev; dev = NULL; s->av->get_format = bsv_vk_pick_format; }
    const int e = avcodec_open2(s->av, codec, NULL);
    if (e < 0) { g_log("bsvdec_vt: decoder %u avcodec_open2 %s: %s", s->id, codec->name, av_err2str(e)); res = kVTVideoDecoderMalfunctionErr; goto out; }
    s->session = session;
    s->config = CFRetain(cfg);
    if (s->colour) CFRelease(s->colour);
    s->colour = colour_of(fd);
    s->colour_said = 0;
    if (s->sei_mdcv) { CFRelease(s->sei_mdcv); s->sei_mdcv = NULL; }
    if (s->sei_cll) { CFRelease(s->sei_cll); s->sei_cll = NULL; }
    s->pf = 0; s->pw = s->ph = 0; s->next = 0; s->x0 = s->y0 = 0;
    if (!s->ring && ring_wanted()) s->ring = malloc(sizeof *s->ring);   // one per session; NULL: no ring
    s->dest_said = 0;
out:
    if (dev) av_buffer_unref(&dev);
    if (res) close_codec(s);
    pthread_mutex_unlock(&s->lock);
    if (res) { atomic_fetch_add(&g_refused, 1); return res; }
    live_add(s);
    atomic_fetch_add(&g_sessions, 1);
    g_log("bsvdec_vt: decoder %u takes %s %dx%d in %s pid %d (%s back end, %zu-byte %s)", s->id, cc, (int)dim.width, (int)dim.height, getprogname(),
          getpid(), g_backend == BSV_DECVT_VULKAN ? "vulkan" : "sw", n, box_name[s->kind]);
    return noErr;
}

// The pool's buffers for this picture layout: stated to the session when the layout first appears or changes.
// The pixel formats the client's destination attributes ask for ("any": none named). VideoToolbox converts each
// picture it gets in another format to one of them before the client's callback (inside the emit).
static void dest_formats(dec *s, char *out, size_t cap)
{
    CFDictionaryRef d = VTDecoderSessionGetDestinationPixelBufferAttributes(s->session);
    CFTypeRef v = d ? CFDictionaryGetValue(d, kCVPixelBufferPixelFormatTypeKey) : NULL;
    size_t o = 0;
    out[0] = 0;
    const CFIndex n = !v ? 0 : CFGetTypeID(v) == CFArrayGetTypeID() ? CFArrayGetCount(v) : 1;
    for (CFIndex i = 0; i < n && o + 6 < cap; i++) {
        CFTypeRef e = CFGetTypeID(v) == CFArrayGetTypeID() ? CFArrayGetValueAtIndex(v, i) : v;
        int32_t f = 0; char c4[5] = "?";
        if (e && CFGetTypeID(e) == CFNumberGetTypeID() && CFNumberGetValue(e, kCFNumberSInt32Type, &f)) fourcc((uint32_t)f, c4);
        o += (size_t)snprintf(out + o, cap - o, "%s%s", o ? " " : "", c4);
    }
    if (!o) snprintf(out, cap, "any");
}

static OSStatus pool_for(dec *s, OSType pf, int w, int h, CVPixelBufferPoolRef *pool)
{
    if (!s->dest_said) {
        s->dest_said = 1;
        char want[128], c4[5]; dest_formats(s, want, sizeof want); fourcc(pf, c4);
        g_log("bsvdec_vt: decoder %u client asks for %s, decoder gives %s", s->id, want, c4);
    }
    if (pf != s->pf || w != s->pw || h != s->ph) {
        CFNumberRef npf = CFNumberCreate(NULL, kCFNumberSInt32Type, &pf), nw = CFNumberCreate(NULL, kCFNumberIntType, &w),
                    nh = CFNumberCreate(NULL, kCFNumberIntType, &h);
        CFDictionaryRef ios = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *k[] = { kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferIOSurfacePropertiesKey,
                            kCVPixelBufferMetalCompatibilityKey };
        const void *v[] = { npf, nw, nh, ios, kCFBooleanTrue };
        CFDictionaryRef attrs = CFDictionaryCreate(NULL, k, v, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const OSStatus st = VTDecoderSessionSetPixelBufferAttributes(s->session, attrs);
        CFRelease(attrs); CFRelease(ios); CFRelease(npf); CFRelease(nw); CFRelease(nh);
        if (s->pf && (w != s->pw || h != s->ph)) {
            g_log("bsvdec_vt: decoder %u geometry %dx%d -> %dx%d (pool status %d)", s->id, s->pw, s->ph, w, h, (int)st);
        } else {
            char c4[5]; fourcc(pf, c4);
            g_log("bsvdec_vt: decoder %u output %s %dx%d (VTDecoderSessionSetPixelBufferAttributes -> %d)", s->id, c4, w, h, (int)st);
        }
        if (st) return st;
        s->pf = pf; s->pw = w; s->ph = h;
        bsv_surfcopy_flush(s->sc);          // the old pool's surfaces are not handed out again
    }
    *pool = VTDecoderSessionGetPixelBufferPool(s->session);
    return *pool ? noErr : kVTAllocationFailedErr;
}

static void no_free(void *opaque, uint8_t *data) { (void)opaque; (void)data; }

// The w x h window at (x0, y0) of a semi-planar picture (NV12 or P010, bps bytes per sample) into the pool buffer.
static void copy_semiplanar(const AVFrame *f, int bps, int x0, int y0, int w, int h, uint8_t *y, size_t ys, uint8_t *uv, size_t uvs)
{
    for (int r = 0; r < h; r++)
        memcpy(y + (size_t)r * ys, f->data[0] + (ptrdiff_t)(y0 + r) * f->linesize[0] + (ptrdiff_t)x0 * bps, (size_t)w * (size_t)bps);
    for (int r = 0; r < (h + 1) / 2; r++)
        memcpy(uv + (size_t)r * uvs, f->data[1] + (ptrdiff_t)(y0 / 2 + r) * f->linesize[1] + (ptrdiff_t)x0 * bps,
               (size_t)((w + 1) / 2) * 2 * (size_t)bps);
}

// The V5 copy of the w x h window at (x0, y0) of Vulkan picture f into pool buffer pb (locked): 1 when it was taken
// (*st set if the copy was lost), 0 when the caller downloads with av_hwframe_transfer_data.
static int v5_copy(dec *s, const AVFrame *f, CVPixelBufferRef pb, int ten, int x0, int y0, int w, int h, OSStatus *st)
{
    if (!g_direct || s->sc_off) return 0;
    int done = 0;
    const char *why = NULL;
    bsv_surf_layout l; bsv_surf_plan p;
    if (!s->sc && !(s->sc = bsv_surfcopy_new(f, &why))) s->sc_off = 1;
    else if (bsv_surf_layout_of(pb, bsv_surfcopy_align(s->sc), &l)) why = "the pool buffer has no IOSurface mapping";
    else if (!(why = bsv_surf_plan_make(&l, bsv_surfcopy_align(s->sc), ten, x0, y0, w, h, f->width, f->height, &p))) {
        int imported = 0;
        const int e = bsv_surfcopy_run(s->sc, f, CVPixelBufferGetIOSurface(pb), &p, &imported, &why);
        if (imported) atomic_fetch_add(&g_imports, 1);
        if (e != -1) { done = 1; gpu_copy(s); }
        if (e == -2) { g_log("bsvdec_vt: decoder %u copy: %s", s->id, why); *st = kVTVideoDecoderMalfunctionErr; }
        else if (!e && !s->copy_said) {
            s->copy_said = 1;
            g_log("bsvdec_vt: decoder %u output: one GPU copy into the IOSurface (import kept; rows %zu/%zu, plane 1 at +%zu)",
                  s->id, l.row[0], l.row[1], l.off[1]);
        }
    }
    if (!done && !s->copy_said) {
        s->copy_said = 1;
        g_log("bsvdec_vt: decoder %u output: av_hwframe_transfer_data (V5 copy not taken: %s)", s->id, why);
    }
    return done;
}

// The w x h window at (s->x0, s->y0) of s->cur (the conformance window) into a new pool buffer.
static OSStatus copy_out(dec *s, int w, int h, CVPixelBufferRef *out)
{
    const AVFrame *f = s->cur;
    const int x0 = s->x0, y0 = s->y0;
    enum AVPixelFormat layout = (enum AVPixelFormat)f->format;
    if (layout == AV_PIX_FMT_VULKAN && f->hw_frames_ctx) layout = ((AVHWFramesContext *)f->hw_frames_ctx->data)->sw_format;
    const int ten = layout == AV_PIX_FMT_YUV420P10LE || layout == AV_PIX_FMT_P010LE;
    if (!ten && layout != AV_PIX_FMT_YUV420P && layout != AV_PIX_FMT_YUVJ420P && layout != AV_PIX_FMT_NV12) {
        g_log("bsvdec_vt: decoder %u picture layout %s not handled", s->id, av_get_pix_fmt_name(layout));
        return kVTVideoDecoderMalfunctionErr;
    }
    const int full = s->av->color_range == AVCOL_RANGE_JPEG || f->color_range == AVCOL_RANGE_JPEG || layout == AV_PIX_FMT_YUVJ420P;
    const OSType pf = ten ? (full ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)
                          : (full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    CVPixelBufferPoolRef pool = NULL;
    const uint64_t tp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    OSStatus st = pool_for(s, pf, w, h, &pool);
    CVPixelBufferRef pb = NULL;
    if (!st) st = CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb);
    const uint64_t tl = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    atomic_fetch_add(&s->pool_ns, tl - tp);
    if (st) return st;
    if ((int)CVPixelBufferGetWidth(pb) < w || (int)CVPixelBufferGetHeight(pb) < h || CVPixelBufferGetPixelFormatType(pb) != pf) {
        CVPixelBufferRelease(pb); return kVTVideoDecoderMalfunctionErr;
    }
    st = CVPixelBufferLockBaseAddress(pb, 0);
    atomic_fetch_add(&s->lock_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - tl);
    if (st) { CVPixelBufferRelease(pb); return st; }
    uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    if (f->format == AV_PIX_FMT_VULKAN && v5_copy(s, f, pb, ten, x0, y0, w, h, &st)) {
        // In the pool buffer through the V5 copy (or lost, with st set).
    } else if (f->format == AV_PIX_FMT_VULKAN) {
        AVFrame *dst = av_frame_alloc();
        int e = dst ? 0 : AVERROR(ENOMEM);
        if (!e && !x0 && !y0) {
            // The GPU copies the picture into the IOSurface's planes (host-imported where FFmpeg can).
            dst->format = layout; dst->width = w; dst->height = h;
            dst->data[0] = y; dst->linesize[0] = (int)ys; dst->data[1] = uv; dst->linesize[1] = (int)uvs;
            dst->buf[0] = av_buffer_create(y, ys * (size_t)h, no_free, NULL, 0);
            dst->buf[1] = av_buffer_create(uv, uvs * (size_t)ch, no_free, NULL, 0);
            e = dst->buf[0] && dst->buf[1] ? av_hwframe_transfer_data(dst, f, 0) : AVERROR(ENOMEM);
            if (e >= 0) { atomic_fetch_add(&g_transfers, 1); gpu_copy(s); }
        } else if (!e) {
            // A window with a left or top offset: the transfer starts at the image origin, so the picture up to the
            // window's far corner comes down to memory and the window is copied out on the CPU.
            dst->format = layout; dst->width = x0 + w; dst->height = y0 + h;
            if (!(e = av_frame_get_buffer(dst, 0)) && !(e = av_hwframe_transfer_data(dst, f, 0))) {
                copy_semiplanar(dst, ten ? 2 : 1, x0, y0, w, h, y, ys, uv, uvs);
                atomic_fetch_add(&g_transfers, 1); gpu_copy(s); cpu_copy(s);
            }
        }
        if (e < 0) { g_log("bsvdec_vt: decoder %u download: %s", s->id, av_err2str(e)); st = kVTVideoDecoderMalfunctionErr; }
        av_frame_free(&dst);
    } else if (layout == AV_PIX_FMT_NV12) {
        copy_semiplanar(f, 1, x0, y0, w, h, y, ys, uv, uvs);
        cpu_copy(s);
    } else if (!ten) {
        cpu_copy(s);
        for (int r = 0; r < h; r++) memcpy(y + (size_t)r * ys, f->data[0] + (ptrdiff_t)(y0 + r) * f->linesize[0] + x0, (size_t)w);
        for (int r = 0; r < ch; r++) {
            const uint8_t *u = f->data[1] + (ptrdiff_t)(y0 / 2 + r) * f->linesize[1] + x0 / 2;
            const uint8_t *v = f->data[2] + (ptrdiff_t)(y0 / 2 + r) * f->linesize[2] + x0 / 2;
            uint8_t *o = uv + (size_t)r * uvs;
            for (int x = 0; x < cw; x++) { o[2 * x] = u[x]; o[2 * x + 1] = v[x]; }
        }
    } else {
        cpu_copy(s);
        for (int r = 0; r < h; r++) {
            const uint16_t *i = (const uint16_t *)(f->data[0] + (ptrdiff_t)(y0 + r) * f->linesize[0]) + x0;
            uint16_t *o = (uint16_t *)(y + (size_t)r * ys);
            for (int x = 0; x < w; x++) o[x] = (uint16_t)(i[x] << 6);
        }
        for (int r = 0; r < ch; r++) {
            const uint16_t *u = (const uint16_t *)(f->data[1] + (ptrdiff_t)(y0 / 2 + r) * f->linesize[1]) + x0 / 2;
            const uint16_t *v = (const uint16_t *)(f->data[2] + (ptrdiff_t)(y0 / 2 + r) * f->linesize[2]) + x0 / 2;
            uint16_t *o = (uint16_t *)(uv + (size_t)r * uvs);
            for (int x = 0; x < cw; x++) { o[2 * x] = (uint16_t)(u[x] << 6); o[2 * x + 1] = (uint16_t)(v[x] << 6); }
        }
    }
    const uint64_t tu = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CVPixelBufferUnlockBaseAddress(pb, 0);
    atomic_fetch_add(&s->lock_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - tu);
    if (st) { CVPixelBufferRelease(pb); return st; }
    attach_colour(s, pb, f);
    *out = pb;
    return noErr;
}

static OSStatus to_pixel_buffer(dec *s, int w, int h, CVPixelBufferRef *out)
{
    const uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const OSStatus st = copy_out(s, w, h, out);
    atomic_fetch_add(&s->copy_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t);
    return st;
}

// The conformance window of the picture just decoded: the offsets of the SPS its first slice names, when that SPS's
// window has the size libavcodec reports (it is the active one); otherwise none.
static void window_of(dec *s, int pictures, const bsv_slice *first)
{
    const bsv_sps *sp = pictures ? bsv_nal_sps_of(&s->ps, first) : NULL;
    if (!pictures) return;                       // no slice in the sample: the window stays
    if (sp && sp->width - sp->crop_l - sp->crop_r == s->av->width && sp->height - sp->crop_t - sp->crop_b == s->av->height) {
        if ((sp->crop_l || sp->crop_t) && !s->window_said++)
            g_log("bsvdec_vt: decoder %u conformance window %dx%d at %d,%d", s->id, s->av->width, s->av->height, sp->crop_l, sp->crop_t);
        s->x0 = sp->crop_l; s->y0 = sp->crop_t;
        return;
    }
    if (!s->window_said++)
        g_log("bsvdec_vt: decoder %u picture %dx%d does not match its SPS window (%s): no offset applied", s->id, s->av->width, s->av->height,
              sp ? "size differs" : "SPS not seen");
    s->x0 = s->y0 = 0;
}

static OSStatus d_decodeFrame(BSVDecoderRef o, BSVDecoderFrame frame, CMSampleBufferRef sb, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info)
{
    dec *s = state(o);
    if (info) *info = 0;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t entry = s->ring ? mach_absolute_time() : 0;
    const unsigned nth = atomic_fetch_add(&g_samples, 1);
    const unsigned sample = atomic_fetch_add(&s->n_samples, 1);
    OSStatus res = noErr;
    VTDecodeInfoFlags fl = 0;
    CVPixelBufferRef pb = NULL;
    pthread_mutex_lock(&s->lock);
    if (!sample || flags != s->last_flags) {
        g_log("bsvdec_vt: decoder %u pid %d sample %u decode flags 0x%x temporal %u", s->id, getpid(), sample,
              (unsigned)flags, !!(flags & kVTDecodeFrame_EnableTemporalProcessing));
        s->last_flags = flags;
    }
    BSVDecoderSession session = s->session;
    CMBlockBufferRef bb = sb ? CMSampleBufferGetDataBuffer(sb) : NULL;
    const size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0;
    if (!s->av || !session) res = kVTInvalidSessionErr;
    else if (!len) res = kVTVideoDecoderBadDataErr;
    else {
        if (s->cap < len + AV_INPUT_BUFFER_PADDING_SIZE) {
            free(s->buf); s->cap = len + AV_INPUT_BUFFER_PADDING_SIZE; s->buf = malloc(s->cap);
            if (!s->buf) s->cap = 0;
        }
        if (!s->buf) res = kVTAllocationFailedErr;
        else if (CMBlockBufferCopyDataBytes(bb, 0, len, s->buf)) res = kVTVideoDecoderBadDataErr;
    }
    int pictures = 0, fields = 0;
    bsv_slice first;
    if (!res && CMGetAttachment(sb, kCMSampleBufferAttachmentKey_ResetDecoderBeforeDecoding, NULL) == kCFBooleanTrue) {
        // A player that flushes (a seek, a loop to the clip's start, a rate change that re-prerolls) marks the first
        // sample after it: references and reorder state from before the jump must not be used for what follows
        // (Apple's decoders reset here; libavcodec's own seek path is avcodec_flush_buffers). Without it a CRA's RASL
        // pictures (HEVC open GOP) or the pictures after an H.264 recovery point decode from the old position's
        // references. H.264's h264_decode_flush keeps the SPS/PPS installed by earlier samples.
        avcodec_flush_buffers(s->av);
        if (s->resets++ < 16) g_log("bsvdec_vt: decoder %u sample %u: ResetDecoderBeforeDecoding, decoder state flushed", s->id, sample);
    }
    if (!res && s->kind <= K_HEVC && bsv_nal_sample(&s->ps, s->buf, len, s->len_size, &pictures, &fields, &first)) res = kVTVideoDecoderBadDataErr;
    int shown = 0;                      // AV1, VP9: the frame this sample shows (a temporal unit or superframe shows one)
    if (!res && pictures == 1 && fields == 1) {
        // A field in a sample of its own, after a parameter set in band turned field coding on (a description that
        // allows it is declined in startSession).
        if (!s->field_said++) g_log("bsvdec_vt: decoder %u sample %lld codes one field: not decoded here", s->id, (long long)s->next);
        res = kVTVideoDecoderBadDataErr;
    }
    if (!res) {
        memset(s->buf + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
        av_packet_unref(s->pkt);
        s->pkt->data = s->buf; s->pkt->size = (int)len;
        s->pkt->pts = s->pkt->dts = s->next++;
        s->ncur = 0;
        av_frame_unref(s->cur);
        int e = avcodec_send_packet(s->av, s->pkt);
        // Drain: every receive_frame decodes what is queued, so at EAGAIN this sample is consumed. libavcodec's
        // display-order pictures are not the output (decode order is); they are dropped here.
        for (int sent = e >= 0;;) {
            const int r = avcodec_receive_frame(s->av, s->frm);
            if (r == AVERROR(EAGAIN)) {
                if (sent) break;
                e = avcodec_send_packet(s->av, s->pkt);
                if (e < 0) break;
                sent = 1;
                continue;
            }
            if (r < 0) { if (r != AVERROR_EOF) e = r; break; }
            if (s->kind >= K_AV1) { av_frame_unref(s->cur); av_frame_move_ref(s->cur, s->frm); shown = 1; }
            else av_frame_unref(s->frm);
        }
        if (e < 0) {
            if (nth < 64) g_log("bsvdec_vt: decoder %u sample %lld (%zu bytes): %s", s->id, (long long)s->next - 1, len, av_err2str(e));
            res = kVTVideoDecoderBadDataErr;
        } else if (!(s->kind >= K_AV1 ? shown : s->ncur) || (flags & kVTDecodeFrame_DoNotOutputFrame)) {
            window_of(s, pictures, &first);
            fl = kVTDecodeInfo_FrameDropped;
        } else if (s->kind >= K_AV1) {
            res = to_pixel_buffer(s, s->cur->width, s->cur->height, &pb);   // the size may change frame to frame
        } else {
            window_of(s, pictures, &first);
            res = to_pixel_buffer(s, s->av->width, s->av->height, &pb);
        }
        av_frame_unref(s->cur);
    }
    int64_t pts_us = INT64_MIN;
    const int track_picture = pb && bsv_picture_requested();
    if (pb && (track_picture || s->ring)) {
        const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
        if (CMTIME_IS_NUMERIC(pts)) pts_us = CMTimeConvertScale(pts, 1000000, kCMTimeRoundingMethod_Default).value;
        IOSurfaceRef surface = CVPixelBufferGetIOSurface(pb);
        if (track_picture && surface) {
            const bsv_picture picture = { .pid = (uint32_t)getpid(), .session = s->id, .epoch = s->resets,
                .sample = sample, .pts_us = pts_us, .seed = IOSurfaceGetSeed(surface) };
            bsv_picture_publish(surface, &picture);
        }
    }
    pthread_mutex_unlock(&s->lock);
    // Emitted outside the decoder's lock: VideoToolbox calls in holding its session lock and the emit takes it too.
    const uint64_t te = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (session) VTDecoderSessionEmitDecodedFrame(session, frame, res, fl, pb);
    atomic_fetch_add(&s->emit_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - te);
    int ring_full = 0;
    if (pb && s->ring) {
        // VideoToolbox serializes a session's decodeFrame calls: the slot is filled, then published.
        const uint64_t emit = mach_absolute_time();
        IOSurfaceRef io = CVPixelBufferGetIOSurface(pb);
        const unsigned n = atomic_load_explicit(&s->ring_n, memory_order_relaxed), at = n % BSV_RING;
        s->ring->e[at].entry = entry; s->ring->e[at].emit = emit; s->ring->e[at].surface = io ? IOSurfaceGetID(io) : 0;
        s->ring->e[at].sample = sample; s->ring->e[at].pts_us = pts_us;
        atomic_store_explicit(&s->ring_n, n + 1, memory_order_release);
        ring_full = n + 1 - s->ring_said >= ring_wanted();
    }
    unsigned shown_n = 0;
    if (pb) { atomic_fetch_add(&g_pictures, 1); shown_n = atomic_fetch_add(&s->n_pictures, 1) + 1; CVPixelBufferRelease(pb); }
    else if (res) { atomic_fetch_add(&g_errors, 1); atomic_fetch_add(&s->n_errors, 1); }
    else { atomic_fetch_add(&g_drops, 1); atomic_fetch_add(&s->n_drops, 1); }
    const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    atomic_fetch_add(&s->busy_ns, t1 - t0);
    atomic_store(&s->last_ns, t1);
    if (tally_due(shown_n) || ring_full) {
        pthread_mutex_lock(&s->lock);
        if (tally_due(shown_n)) tally(s, shown_n == 1 ? "first picture" : "running");
        if (ring_full && !s->tally_said) ring_dump(s);   // the ring is full: out with it, then on
        pthread_mutex_unlock(&s->lock);
    }
    return res;
}

static OSStatus d_copySupported(BSVDecoderRef o, CFDictionaryRef *out)
{
    (void)o;
    if (!out) return kVTParameterErr;
    const void *pk[] = { kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey };
    const void *k[] = { kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                       kVTDecompressionPropertyKey_RealTime, kVTDecompressionPropertyKey_ThreadCount };
    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        const void *pv[] = { i == 2 ? kVTPropertyType_Number : kVTPropertyType_Boolean,
                            i ? kVTPropertyReadWriteStatus_ReadWrite : kVTPropertyReadWriteStatus_ReadOnly };
        CFDictionaryRef metadata = CFDictionaryCreate(NULL, pk, pv, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(dict, k[i], metadata);
        CFRelease(metadata);
    }
    *out = dict;
    return noErr;
}

static OSStatus d_setProperties(BSVDecoderRef o, CFDictionaryRef props)
{
    if (!props) return kVTParameterErr;
    CFTypeRef value = CFDictionaryGetValue(props, kVTDecompressionPropertyKey_RealTime);
    if (value) {
        const OSStatus st = b_setProperty(o, kVTDecompressionPropertyKey_RealTime, value);
        if (st) return st;
    }
    value = CFDictionaryGetValue(props, kVTDecompressionPropertyKey_ThreadCount);
    return value ? b_setProperty(o, kVTDecompressionPropertyKey_ThreadCount, value) : noErr;
}

static OSStatus d_copySerializable(BSVDecoderRef o, CFAllocatorRef al, CFDictionaryRef *out)
{
    (void)o; (void)al;
    *out = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return noErr;
}

// Keep the session for an unchanged configuration box. avc3 can replace SPS/PPS in its samples through
// bsv_nal_sample and libavcodec. For a changed avc1 configuration the client creates a session with the new avcC.
static Boolean d_canAccept(BSVDecoderRef o, CMFormatDescriptionRef fd)
{
    dec *s = state(o);
    pthread_mutex_lock(&s->lock);
    CFDataRef cfg = fd && CMFormatDescriptionGetMediaSubType(fd) == s->codec ? config_box(fd, s->kind) : NULL;
    const Boolean ok = cfg && s->config && CFEqual(cfg, s->config);
    pthread_mutex_unlock(&s->lock);
    return ok;
}

// Every frame went back in its own decode call; nothing waits here.
static OSStatus d_finishDelayed(BSVDecoderRef o) { (void)o; return noErr; }

// The tables are filled at registration, not initialised statically: the 4-byte packing puts their function
// pointers off 8-byte alignment, which static relocations do not allow (as bsv_stub.c).
static BSVBaseClass g_base;
static BSVDecoderClass g_dec;
static BSVDecoderVTable g_vt;

static void fill_tables(void)
{
    g_base.version = 1;
    g_base.derivedStorageSize = sizeof(dec *);
    g_base.invalidate = b_invalidate;
    g_base.finalize = b_finalize;
    g_base.copyDebugDescription = b_desc;
    g_base.copyProperty = b_copyProperty;
    g_base.setProperty = b_setProperty;
    g_dec.version = 1;
    g_dec.startSession = d_startSession;
    g_dec.decodeFrame = d_decodeFrame;
    g_dec.copySupportedPropertyDictionary = d_copySupported;
    g_dec.setProperties = d_setProperties;
    g_dec.copySerializableProperties = d_copySerializable;
    g_dec.canAcceptFormatDescription = d_canAccept;
    g_dec.finishDelayedFrames = d_finishDelayed;
    g_vt.base.baseClass = &g_base;
    g_vt.decoderClass = &g_dec;
}

static OSStatus factory(FourCharCode codec, CFAllocatorRef al, BSVDecoderRef *out)
{
    if (!out) return kVTParameterErr;
    *out = NULL;
    dec *s = calloc(1, sizeof *s);
    if (!s) return kVTAllocationFailedErr;
    pthread_mutex_init(&s->lock, NULL);
    s->codec = codec;
    s->hevc = codec == 'hvc1' || codec == 'hev1';
    s->kind = s->hevc ? K_HEVC : codec == 'av01' ? K_AV1 : codec == 'vp09' ? K_VP9 : K_H264;
    s->real_time = 1;                    // kVTDecompressionPropertyKey_RealTime defaults to true.
    s->id = atomic_fetch_add(&g_ids, 1) + 1;
    CMBaseObjectRef obj = NULL;
    const OSStatus st = CMDerivedObjectCreate(al, &g_vt.base, VTVideoDecoderGetClassID(), &obj);
    if (st || !obj) {
        g_log("bsvdec_vt: CMDerivedObjectCreate -> %d", (int)st);
        pthread_mutex_destroy(&s->lock); free(s);
        return st ? st : kVTAllocationFailedErr;
    }
    *(dec **)CMBaseObjectGetDerivedStorage(obj) = s;
    *out = obj;
    return noErr;
}

static int reg(int backend, const char *icd, bsv_decvt_log_fn log)
{
    if (!log || (backend != BSV_DECVT_SW && backend != BSV_DECVT_VULKAN)) return -1;
    if (backend == BSV_DECVT_VULKAN && (!icd || strlen(icd) >= sizeof g_icd)) return -1;
    if (g_backend >= 0) return g_backend == backend ? BSV_DECVT_CODECS : -1;   // registered once per process
    g_log = log;
    g_backend = backend;
    if (icd) memcpy(g_icd, icd, strlen(icd) + 1);
    const char *copy = getenv("BSVDEC_VT_COPY");
    g_direct = !(copy && !strcmp(copy, "transfer"));
    av_log_set_level(AV_LOG_ERROR);
    fill_tables();
    atexit(at_exit);
    static const struct { FourCharCode c; const char *id; } t[] = {
        { 'avc1', "org.bigsurf.videodecoder.avc" }, { 'avc3', "org.bigsurf.videodecoder.avc" },
        { 'hvc1', "org.bigsurf.videodecoder.hevc" }, { 'hev1', "org.bigsurf.videodecoder.hevc" },
        { 'av01', "org.bigsurf.videodecoder.av1" }, { 'vp09', "org.bigsurf.videodecoder.vp9" } };
    int rating = 1000, ok = 0;
    CFNumberRef nr = CFNumberCreate(NULL, kCFNumberIntType, &rating);
    CFStringRef name = b_desc(NULL);
    // HEVC on the media engine also states its profiles and level (#582): VTCopyHEVCDecoderCapabilitiesDictionary
    // builds kVTHEVCDecoderCapability_PerProfileSupport from each registered decoder's VTSupportedProfileArray,
    // VTMaxDecodeLevel, VTMaxPlaybackLevel and VTIsHardwareAccelerated (25G241 VideoToolbox 0x7ff815878ab9), and
    // AVPlayer.eligibleForHDRPlayback (MediaToolbox FPSupport_EligibleForHDRPlayback, 0x7ff8166679c4) needs profile
    // 2, Main 10, hardware accelerated there. Without the array this decoder adds no profile at all. Profiles as
    // unsupported() takes them; level 5.1 (general_level_idc 153), 4K at 60 frames per second.
    const int prof[] = { 1, 2, 3 }, level = 153;
    CFNumberRef pn[3];
    for (int i = 0; i < 3; i++) pn[i] = CFNumberCreate(NULL, kCFNumberIntType, &prof[i]);
    CFArrayRef profiles = CFArrayCreate(NULL, (const void **)pn, 3, &kCFTypeArrayCallBacks);
    for (int i = 0; i < 3; i++) CFRelease(pn[i]);
    CFNumberRef lv = CFNumberCreate(NULL, kCFNumberIntType, &level);
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        CFStringRef id = CFStringCreateWithCString(NULL, t[i].id, kCFStringEncodingUTF8);
        const void *k[] = { CFSTR("CMClassImplementationID"), CFSTR("CMClassImplementationName"), CFSTR("VTRating"), CFSTR("VTIsHardwareAccelerated"),
                            CFSTR("VTSupportedProfileArray"), CFSTR("VTMaxDecodeLevel"), CFSTR("VTMaxPlaybackLevel") };
        const void *v[] = { id, name, nr, kCFBooleanTrue, profiles, lv, lv };
        const int hevc_hw = (t[i].c == 'hvc1' || t[i].c == 'hev1') && backend == BSV_DECVT_VULKAN;
        CFDictionaryRef d = CFDictionaryCreate(NULL, k, v, hevc_hw ? 7 : 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const OSStatus st = VTRegisterVideoDecoderWithInfo(t[i].c, d, factory);
        CFRelease(d); CFRelease(id);
        char cc[5]; fourcc(t[i].c, cc);
        log("bsvdec_vt: %s %s in %s pid %d (VTRegisterVideoDecoderWithInfo -> %d, rating 1000, %s back end)", st ? "NOT registered" : "registered", cc,
            getprogname(), getpid(), (int)st, backend == BSV_DECVT_VULKAN ? "vulkan" : "sw");
        if (!st) ok++;
    }
    CFRelease(name); CFRelease(nr); CFRelease(profiles); CFRelease(lv);
    // VideoToolbox creates no vp09 session in a process, whatever decoder is registered for it, until this call has
    // been made (VTDecompressionSessionCreate -> -12906 before it; vtdec_test on macOS 27). It also registers Apple's
    // VP9 decoder where the system has one, which ranks below this one. WebKit makes the same call for its own VP9.
    VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
    return ok;
}

static void counts(bsv_decvt_counts *o)
{
    o->sessions = atomic_load(&g_sessions); o->refused = atomic_load(&g_refused); o->samples = atomic_load(&g_samples);
    o->pictures = atomic_load(&g_pictures); o->drops = atomic_load(&g_drops); o->errors = atomic_load(&g_errors);
}

static void copies(bsv_decvt_copies *o)
{
    o->gpu_copies = atomic_load(&g_gpu_copies); o->cpu_copies = atomic_load(&g_cpu_copies);
    o->transfers = atomic_load(&g_transfers); o->imports = atomic_load(&g_imports);
}

const bsv_decvt_api *BSVDecVT_API(void)
{
    static const bsv_decvt_api api = { BSV_DECVT_API_VERSION, reg, counts, copies };
    return &api;
}
