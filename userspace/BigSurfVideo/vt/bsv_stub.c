// libbsvstub.dylib (#112 stage V0): a VideoToolbox decoder that
// decodes nothing. The Metal plugin's Intel branch registers it in-process (bigsurf-metal-vtstub / NVMTL_VTSTUB);
// it logs what VideoToolbox asks of it and declines every session, so VideoToolbox falls back to its own decoder
// (experiment X4). What it logs answers X2 (call order and time after process start), X3 (process, format,
// destination pixel buffer attributes) and X5 (which processes ask at all).
//
// Modes: BSV_STUB_SESSION (1): the factory makes a decoder; startSession logs the format description and the
// destination attributes and fails with kVTVideoDecoderUnsupportedDataFormatErr. BSV_STUB_FACTORY (2): the factory
// logs the codec and fails with kVTVideoDecoderNotAvailableNowErr (the plan's V0 shape; nothing beyond the codec is
// seen). Registered for avc1, hvc1, hev1, av01 and vp09 at rating 1000, hardware accelerated, so it is asked first.
#include "bsv_stub.h"
#include "bsv_vt_spi.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>

static bsv_log_fn g_log;
static int g_mode;
static _Atomic unsigned g_factory, g_start, g_decode, g_session;

// Milliseconds since this process started (kinfo_proc's start time), -1 when unknown.
static long long ms_since_start(void)
{
    struct kinfo_proc kp; size_t n = sizeof kp;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
    if (sysctl(mib, 4, &kp, &n, NULL, 0) || n != sizeof kp) return -1;
    struct timeval now; gettimeofday(&now, NULL);
    const struct timeval s = kp.kp_proc.p_un.__p_starttime;
    return (long long)(now.tv_sec - s.tv_sec) * 1000 + (now.tv_usec - s.tv_usec) / 1000;
}

static void fourcc(uint32_t c, char out[5])
{
    for (int i = 0; i < 4; i++) { const char ch = (char)(c >> (24 - 8 * i)); out[i] = ch >= 32 && ch < 127 ? ch : '?'; }
    out[4] = 0;
}

static void cfstr(CFTypeRef v, char *buf, size_t n)
{
    buf[0] = 0;
    if (!v) { snprintf(buf, n, "-"); return; }
    if (CFGetTypeID(v) == CFStringGetTypeID()) { if (!CFStringGetCString(v, buf, (CFIndex)n, kCFStringEncodingUTF8)) snprintf(buf, n, "?"); return; }
    if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        long long x = 0; CFNumberGetValue(v, kCFNumberLongLongType, &x);
        if (x > 0x20202020 && x <= 0x7e7e7e7e) { char cc[5]; fourcc((uint32_t)x, cc); snprintf(buf, n, "%lld'%s'", x, cc); }
        else snprintf(buf, n, "%lld", x);
        return;
    }
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) { snprintf(buf, n, "%s", CFBooleanGetValue(v) ? "true" : "false"); return; }
    if (CFGetTypeID(v) == CFArrayGetTypeID()) {
        size_t at = 0; at += (size_t)snprintf(buf, n, "[");
        for (CFIndex i = 0; i < CFArrayGetCount(v) && at + 16 < n; i++) {
            char e[48]; cfstr(CFArrayGetValueAtIndex(v, i), e, sizeof e);
            at += (size_t)snprintf(buf + at, n - at, "%s%s", i ? "," : "", e);
        }
        if (at + 1 < n) snprintf(buf + at, n - at, "]");
        return;
    }
    if (CFGetTypeID(v) == CFDictionaryGetTypeID()) { snprintf(buf, n, "{%ld keys}", (long)CFDictionaryGetCount(v)); return; }
    if (CFGetTypeID(v) == CFDataGetTypeID()) { snprintf(buf, n, "<%ld bytes>", (long)CFDataGetLength(v)); return; }
    snprintf(buf, n, "(type %lu)", (unsigned long)CFGetTypeID(v));
}

// One log line per key=value of d, prefixed by what; nested dictionaries one level down as key.subkey.
static void log_dict(const char *what, CFDictionaryRef d, int depth)
{
    if (!d) { g_log("vtstub: %s: none", what); return; }
    const CFIndex n = CFDictionaryGetCount(d);
    if (!depth) g_log("vtstub: %s: %ld keys", what, (long)n);
    if (n <= 0 || n > 64) return;
    const void *keys[64], *vals[64];
    CFDictionaryGetKeysAndValues(d, keys, vals);
    for (CFIndex i = 0; i < n; i++) {
        char k[160], v[320], sub[200];
        cfstr(keys[i], k, sizeof k);
        if (CFGetTypeID(vals[i]) == CFDictionaryGetTypeID() && depth < 1) {
            snprintf(sub, sizeof sub, "%s %s", what, k);
            g_log("vtstub: %s %s: %ld keys", what, k, (long)CFDictionaryGetCount(vals[i]));
            log_dict(sub, vals[i], depth + 1);
            continue;
        }
        cfstr(vals[i], v, sizeof v);
        g_log("vtstub: %s %s = %s", what, k, v);
    }
}

typedef struct { uint32_t codec; unsigned id; } stub_state;

static OSStatus b_invalidate(CMBaseObjectRef o) { (void)o; return noErr; }
static void b_finalize(CMBaseObjectRef o) { (void)o; }
static CFStringRef b_desc(CMBaseObjectRef o) { (void)o; return CFStringCreateWithCString(NULL, "BigSurf VT stub decoder", kCFStringEncodingUTF8); }

static OSStatus b_copyProperty(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef al, void *out)
{
    (void)al;
    const stub_state *s = CMBaseObjectGetDerivedStorage(o);
    char k[160]; cfstr(key, k, sizeof k);
    g_log("vtstub: decoder %u copyProperty %s (not available)", s->id, k);
    if (out) *(CFTypeRef *)out = NULL;
    return -12783;                              /* kCMBaseObjectError_ValueNotAvailable */
}
static OSStatus b_setProperty(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
    const stub_state *s = CMBaseObjectGetDerivedStorage(o);
    char k[160], v[320]; cfstr(key, k, sizeof k); cfstr(value, v, sizeof v);
    g_log("vtstub: decoder %u setProperty %s = %s", s->id, k, v);
    return noErr;
}

static OSStatus d_startSession(BSVDecoderRef o, BSVDecoderSession session, CMVideoFormatDescriptionRef fd)
{
    const stub_state *s = CMBaseObjectGetDerivedStorage(o);
    atomic_fetch_add(&g_start, 1);
    char cc[5], sub[5]; fourcc(s->codec, cc); fourcc(fd ? CMFormatDescriptionGetMediaSubType(fd) : 0, sub);
    const CMVideoDimensions dim = fd ? CMVideoFormatDescriptionGetDimensions(fd) : (CMVideoDimensions){ 0, 0 };
    g_log("vtstub: decoder %u startSession codec %s format %s %dx%d in %s pid %d at +%lld ms", s->id, cc, sub,
          (int)dim.width, (int)dim.height, getprogname(), getpid(), ms_since_start());
    char what[64];
    snprintf(what, sizeof what, "decoder %u format extension", s->id);
    log_dict(what, fd ? CMFormatDescriptionGetExtensions(fd) : NULL, 0);
    snprintf(what, sizeof what, "decoder %u destination", s->id);
    log_dict(what, session ? VTDecoderSessionGetDestinationPixelBufferAttributes(session) : NULL, 0);
    g_log("vtstub: decoder %u declines the session (kVTVideoDecoderUnsupportedDataFormatErr): VideoToolbox picks the next decoder", s->id);
    return kVTVideoDecoderUnsupportedDataFormatErr;
}
static OSStatus d_decodeFrame(BSVDecoderRef o, BSVDecoderFrame f, CMSampleBufferRef sb, VTDecodeFrameFlags fl, VTDecodeInfoFlags *info)
{
    (void)f; (void)sb;
    const stub_state *s = CMBaseObjectGetDerivedStorage(o);
    if (atomic_fetch_add(&g_decode, 1) < 4) g_log("vtstub: decoder %u decodeFrame flags 0x%x after a declined session: bad data", s->id, (unsigned)fl);
    if (info) *info = 0;
    return kVTVideoDecoderBadDataErr;
}
static OSStatus d_copySupported(BSVDecoderRef o, CFDictionaryRef *out)
{
    const stub_state *s = CMBaseObjectGetDerivedStorage(o);
    g_log("vtstub: decoder %u copySupportedPropertyDictionary (empty)", s->id);
    *out = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return noErr;
}
static OSStatus d_setProperties(BSVDecoderRef o, CFDictionaryRef props)
{
    const stub_state *s = CMBaseObjectGetDerivedStorage(o);
    char what[64]; snprintf(what, sizeof what, "decoder %u setProperties", s->id);
    log_dict(what, props, 0);
    return noErr;
}
static OSStatus d_copySerializable(BSVDecoderRef o, CFAllocatorRef al, CFDictionaryRef *out)
{
    (void)o; (void)al;
    *out = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return noErr;
}
static Boolean d_canAccept(BSVDecoderRef o, CMFormatDescriptionRef fd)
{
    const stub_state *s = CMBaseObjectGetDerivedStorage(o);
    const CMVideoDimensions dim = fd ? CMVideoFormatDescriptionGetDimensions(fd) : (CMVideoDimensions){ 0, 0 };
    g_log("vtstub: decoder %u canAcceptFormatDescription %dx%d: no", s->id, (int)dim.width, (int)dim.height);
    return false;
}
static OSStatus d_finishDelayed(BSVDecoderRef o) { (void)o; return noErr; }

// The tables are filled at registration, not initialised statically: the 4-byte packing puts their function
// pointers off 8-byte alignment, which static relocations do not allow (ld disables chained fixups for it).
static BSVBaseClass g_base;
static BSVDecoderClass g_dec;
static BSVDecoderVTable g_vt;

static void fill_tables(void)
{
    g_base.version = 1;
    g_base.derivedStorageSize = sizeof(stub_state);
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

static OSStatus stub_factory(FourCharCode codec, CFAllocatorRef al, BSVDecoderRef *out)
{
    const unsigned call = atomic_fetch_add(&g_factory, 1) + 1;
    char cc[5]; fourcc(codec, cc);
    g_log("vtstub: factory call %u codec %s in %s pid %d at +%lld ms (mode %s)", call, cc, getprogname(), getpid(),
          ms_since_start(), g_mode == BSV_STUB_FACTORY ? "factory: declined here" : "session");
    if (!out) return kVTParameterErr;
    *out = NULL;
    if (g_mode == BSV_STUB_FACTORY) return kVTVideoDecoderNotAvailableNowErr;
    CMBaseObjectRef obj = NULL;
    const OSStatus st = CMDerivedObjectCreate(al, &g_vt.base, VTVideoDecoderGetClassID(), &obj);
    if (st || !obj) { g_log("vtstub: CMDerivedObjectCreate -> %d", (int)st); return st ? st : kVTAllocationFailedErr; }
    stub_state *s = CMBaseObjectGetDerivedStorage(obj);
    s->codec = codec;
    s->id = atomic_fetch_add(&g_session, 1) + 1;
    *out = obj;
    return noErr;
}

int BSVStub_Register(int mode, bsv_log_fn log)
{
    if (!log || (mode != BSV_STUB_SESSION && mode != BSV_STUB_FACTORY)) return -1;
    g_log = log;
    g_mode = mode;
    fill_tables();
    static const struct { FourCharCode c; const char *id; } t[] = {
        { 'avc1', "org.bigsurf.videodecoder.stub.avc" }, { 'hvc1', "org.bigsurf.videodecoder.stub.hevc" },
        { 'hev1', "org.bigsurf.videodecoder.stub.hevc" }, { 'av01', "org.bigsurf.videodecoder.stub.av1" },
        { 'vp09', "org.bigsurf.videodecoder.stub.vp9" } };
    int rating = 1000, ok = 0;
    CFNumberRef nr = CFNumberCreate(NULL, kCFNumberIntType, &rating);
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        CFStringRef id = CFStringCreateWithCString(NULL, t[i].id, kCFStringEncodingUTF8);
        const void *k[] = { CFSTR("CMClassImplementationID"), CFSTR("CMClassImplementationName"), CFSTR("VTRating"), CFSTR("VTIsHardwareAccelerated") };
        const void *v[] = { id, CFSTR("BigSurf VT stub (declines)"), nr, kCFBooleanTrue };
        CFDictionaryRef d = CFDictionaryCreate(NULL, k, v, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const OSStatus st = VTRegisterVideoDecoderWithInfo(t[i].c, d, stub_factory);
        CFRelease(d); CFRelease(id);
        char cc[5]; fourcc(t[i].c, cc);
        log("vtstub: %s %s in %s pid %d at +%lld ms (VTRegisterVideoDecoderWithInfo -> %d, rating 1000)",
            st ? "NOT registered" : "registered", cc, getprogname(), getpid(), ms_since_start(), (int)st);
        if (!st) ok++;
    }
    CFRelease(nr);
    return ok;
}

void BSVStub_Counts(unsigned *factory, unsigned *start, unsigned *decode)
{
    if (factory) *factory = atomic_load(&g_factory);
    if (start) *start = atomic_load(&g_start);
    if (decode) *decode = atomic_load(&g_decode);
}
