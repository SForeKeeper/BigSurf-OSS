// V0 host test (#112): libbsvstub.dylib registered in-process, then a real
// VTDecompressionSession for HEVC and H.264 (frames encoded here by VideoToolbox's own encoder). Passes when
// VideoToolbox asked the stub's factory, the stub declined, and Apple's decoder still produced every frame (X4).
//
//   vtstub_test <libbsvstub.dylib> session|factory
#define BSV_STUB_NO_PROTOTYPES
#include "../vt/bsv_stub.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

enum { W = 320, H = 240, FRAMES = 12 };

static void tlog(const char *fmt, ...)
{
    va_list a; va_start(a, fmt); fputs("  ", stderr); vfprintf(stderr, fmt, a); fputc('\n', stderr); va_end(a);
}

typedef struct { CMSampleBufferRef s[FRAMES]; int n; } encoded;

static void on_encoded(void *ref, void *src, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb)
{
    (void)src; (void)fl;
    encoded *e = ref;
    if (st == noErr && sb && e->n < FRAMES) { CFRetain(sb); e->s[e->n++] = sb; }
}

static int encode(CMVideoCodecType codec, encoded *e)
{
    VTCompressionSessionRef cs = NULL;
    if (VTCompressionSessionCreate(NULL, W, H, codec, NULL, NULL, NULL, on_encoded, e, &cs)) return -1;
    VTSessionSetProperty(cs, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(cs, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    for (int i = 0; i < FRAMES; i++) {
        CVPixelBufferRef pb = NULL;
        if (CVPixelBufferCreate(NULL, W, H, kCVPixelFormatType_32BGRA, NULL, &pb)) return -1;
        CVPixelBufferLockBaseAddress(pb, 0);
        uint8_t *p = CVPixelBufferGetBaseAddress(pb);
        const size_t stride = CVPixelBufferGetBytesPerRow(pb);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                uint8_t *px = p + (size_t)y * stride + (size_t)x * 4;
                px[0] = (uint8_t)(x + 4 * i); px[1] = (uint8_t)(y - 3 * i); px[2] = (uint8_t)((x ^ y) + i); px[3] = 255;
            }
        CVPixelBufferUnlockBaseAddress(pb, 0);
        const OSStatus st = VTCompressionSessionEncodeFrame(cs, pb, CMTimeMake(i, 30), CMTimeMake(1, 30), NULL, NULL, NULL);
        CVPixelBufferRelease(pb);
        if (st) return -1;
    }
    VTCompressionSessionCompleteFrames(cs, kCMTimeInvalid);
    VTCompressionSessionInvalidate(cs);
    CFRelease(cs);
    return e->n;
}

static int g_decoded, g_errors;
static void (*BSVStub_Counts)(unsigned *, unsigned *, unsigned *);
static void on_decoded(void *ref, void *src, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef ib, CMTime pts, CMTime dur)
{
    (void)ref; (void)src; (void)fl; (void)pts; (void)dur;
    if (st == noErr && ib) g_decoded++; else g_errors++;
}

static int run_codec(const char *name, CMVideoCodecType codec, int mode)
{
    encoded e = { .n = 0 };
    if (encode(codec, &e) != FRAMES) { fprintf(stderr, "%s: encoder gave %d of %d frames\n", name, e.n, FRAMES); return 1; }
    unsigned f0, s0, d0, f1, s1, d1;
    BSVStub_Counts(&f0, &s0, &d0);
    CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(e.s[0]);
    const VTDecompressionOutputCallbackRecord cb = { on_decoded, NULL };
    VTDecompressionSessionRef ds = NULL;
    const OSStatus st = VTDecompressionSessionCreate(NULL, fd, NULL, NULL, &cb, &ds);
    if (st) { fprintf(stderr, "%s: VTDecompressionSessionCreate -> %d (no fallback after the stub declined)\n", name, (int)st); return 1; }
    CFBooleanRef hw = NULL;
    VTSessionCopyProperty(ds, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hw);
    g_decoded = g_errors = 0;
    for (int i = 0; i < e.n; i++) {
        VTDecodeInfoFlags info = 0;
        if (VTDecompressionSessionDecodeFrame(ds, e.s[i], 0, NULL, &info)) g_errors++;
    }
    VTDecompressionSessionWaitForAsynchronousFrames(ds);
    VTDecompressionSessionInvalidate(ds);
    CFRelease(ds);
    for (int i = 0; i < e.n; i++) CFRelease(e.s[i]);
    BSVStub_Counts(&f1, &s1, &d1);
    fprintf(stderr, "%s: factory %u, startSession %u, stub decodeFrame %u; decoded %d of %d, errors %d, hardware %s\n", name,
            f1 - f0, s1 - s0, d1 - d0, g_decoded, FRAMES, g_errors, hw == kCFBooleanTrue ? "yes" : hw ? "no" : "?");
    if (hw) CFRelease(hw);
    int bad = 0;
    if (f1 == f0) { fprintf(stderr, "%s: the stub's factory was never asked\n", name); bad = 1; }
    if (mode == BSV_STUB_SESSION && s1 == s0) { fprintf(stderr, "%s: no startSession on the stub\n", name); bad = 1; }
    if (mode == BSV_STUB_FACTORY && s1 != s0) { fprintf(stderr, "%s: startSession after the factory declined\n", name); bad = 1; }
    if (d1 != d0 || g_decoded != FRAMES || g_errors) bad = 1;
    return bad;
}

int main(int argc, char **argv)
{
    if (argc != 3 || (strcmp(argv[2], "session") && strcmp(argv[2], "factory"))) {
        fprintf(stderr, "usage: vtstub_test <libbsvstub.dylib> session|factory\n");
        return 2;
    }
    const int mode = strcmp(argv[2], "session") ? BSV_STUB_FACTORY : BSV_STUB_SESSION;
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 2; }
    int (*reg)(int, bsv_log_fn) = (int (*)(int, bsv_log_fn))dlsym(h, "BSVStub_Register");
    BSVStub_Counts = (void (*)(unsigned *, unsigned *, unsigned *))dlsym(h, "BSVStub_Counts");
    if (!reg || !BSVStub_Counts) { fprintf(stderr, "stub lacks its entry points\n"); return 2; }
    const int n = reg(mode, tlog);
    if (n != 5) { fprintf(stderr, "registered %d of 5 codecs\n", n); return 1; }
    const int bad = run_codec("hevc", kCMVideoCodecType_HEVC, mode) | run_codec("h264", kCMVideoCodecType_H264, mode);
    fprintf(stderr, "vtstub_test %s: %s\n", argv[2], bad ? "FAIL" : "pass");
    return bad;
}
