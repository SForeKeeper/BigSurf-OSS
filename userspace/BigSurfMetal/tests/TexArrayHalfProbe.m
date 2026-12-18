// #105 N4: the mediaanalysisd job hang in a test process. Runs two of the Espresso kernels mediaanalysisd ran through
// the NIR route (TARR_elementwise_mulc_f16_pack4 and write_tex2darray_4h_unpacked: half4 writes into a
// texture2d_array<half>) through the installed plugin on 2D-array rgba16Float textures shaped like a network layer,
// and checks every texel against the CPU. One route per process: the operator sets NVMTL_SHADER_COMPILER=spirv or
// nir-fallback (or nir). A watchdog ends the process after 20 s without completion (exit 3), so a hung GPU job is
// seen here instead of in mediaanalysisd.
//
// tex-array-half-probe [--library PATH] [--width W] [--height H] [--slices S] [--tg XxY] [--kernel mulc|write|both]
//   --library  default /System/Library/PrivateFrameworks/Espresso.framework/Versions/Current/Resources/default.metallib
//   defaults   W 76 H 76 S 8 (32 channels, as the log's 76x76 heap textures), threadgroup 8x8
// Exit 0 every texel matches, 1 a mismatch (the first ones are printed), 3 watchdog, 4 device/library/pipeline error.
//
// #624 stage 5, a lost exec queue in a test process:
// tex-array-half-probe --present-loop SECONDS [--frames-after N] [--interval-ms MS] [--texel-check on|off] [--bundle PATH]
//   One small frame after another, each its own command buffer: a clear pass on a 32x32 BGRA8 target with a colour
//   that changes per frame and a blit of the target to a shared buffer; every texel is checked. Paced at MS (default
//   16) per frame. An errored command buffer does not end the loop; a nil commandBuffer does, and is a failure. The
//   loop ends when N (default 60) frames have completed after the first error, or after SECONDS. "READY pid=P" is
//   printed after the first completed frame, so an operator can then kill the queue from outside
//   (sudo sysctl debug.bigsurfxe_kill_queue=P). At exit one JSON line: pid, frames completed before the first error,
//   each errored buffer's MTLCommandBufferError code and description, frames completed after it and how many of those
//   passed the texel check, ms from the first error to the first completed frame after it, and the plugin's
//   device.recovered from this process's route counter file when the file names this pid (a nir route only).
//   --texel-check off: the readback is not checked (the xe noop shim runs no GPU work).
//   --bundle: host only, dlopen the plugin and use an uninitialised BigSurfMTLDevice, as tests/QueueBanFrameTests.m.
//   A watchdog ends the process after 20 s without a finished frame (exit 3). Exit 0 at least one errored buffer, all
//   with code 1 or 2, N frames after it, no nil buffer and no texel mismatch; 1 otherwise; 5 no error within SECONDS.
//
// Build (x86_64, the kit's deployment target):
//   xcrun clang -arch x86_64 -mmacosx-version-min=14.4 -fobjc-arc -O2 -Wall -Werror \
//     userspace/BigSurfMetal/tests/TexArrayHalfProbe.m -framework Foundation -framework Metal -o tex-array-half-probe
// Host, over the xe noop shim (userspace/BigSurfXe/shim/build.py --userland build/xe-userland-017) and a plugin bundle
// on userland 017 (metal-kit-047):
//   env -i PATH=/usr/bin:/bin HOME=$T TMPDIR=$T MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl \
//     DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib BSXE_XE_SHIM_BAN_AT=20 NVMTL_NO_POOL_REUSE=1 \
//     NVMTL_LOG_PATH=$T/nvmtl.log ./tex-array-half-probe --present-loop 20 --frames-after 10 --texel-check off \
//     --bundle <kit>/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <math.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint16_t f2h(float f) {   // float -> IEEE half, round to nearest even (the values used are exact halves)
    uint32_t x; memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u; int e = (int)((x >> 23) & 0xff) - 127 + 15; uint32_t m = x & 0x7fffffu;
    if (((x >> 23) & 0xff) == 0xff) return (uint16_t)(sign | 0x7c00u | (m ? 0x200u : 0));
    if (e >= 31) return (uint16_t)(sign | 0x7c00u);
    if (e <= 0) {
        if (e < -10) return (uint16_t)sign;
        m |= 0x800000u; const int shift = 14 - e; uint32_t h = m >> shift; const uint32_t rem = m & ((1u << shift) - 1), half = 1u << (shift - 1);
        if (rem > half || (rem == half && (h & 1))) h++;
        return (uint16_t)(sign | h);
    }
    uint32_t h = (uint32_t)(e << 10) | (m >> 13); const uint32_t rem = m & 0x1fffu;
    if (rem > 0x1000u || (rem == 0x1000u && (h & 1))) h++;
    return (uint16_t)(sign | h);
}
static float h2f(uint16_t h) {
    const uint32_t sign = (uint32_t)(h & 0x8000u) << 16; int e = (h >> 10) & 0x1f; uint32_t m = h & 0x3ffu, x;
    if (e == 0) { if (!m) x = sign; else { e = 1; while (!(m & 0x400u)) { m <<= 1; e--; } m &= 0x3ffu; x = sign | (uint32_t)(e + 112) << 23 | m << 13; } }
    else if (e == 31) x = sign | 0x7f800000u | m << 13;
    else x = sign | (uint32_t)(e + 112) << 23 | m << 13;
    float f; memcpy(&f, &x, 4); return f;
}

static id<MTLDevice> gDev; static id<MTLCommandQueue> gQ;
static id<MTLTexture> arrayTexture(NSUInteger w, NSUInteger h, NSUInteger s) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:w height:h mipmapped:NO];
    d.textureType = MTLTextureType2DArray; d.arrayLength = s; d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    return [gDev newTextureWithDescriptor:d];
}
static void blitSlices(id<MTLTexture> t, id<MTLBuffer> b, BOOL up) {
    id<MTLCommandBuffer> cb = [gQ commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    const NSUInteger row = t.width * 8, img = row * t.height;
    for (NSUInteger s = 0; s < t.arrayLength; s++) {
        if (up) [e copyFromBuffer:b sourceOffset:s * img sourceBytesPerRow:row sourceBytesPerImage:img sourceSize:MTLSizeMake(t.width, t.height, 1)
                        toTexture:t destinationSlice:s destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        else [e copyFromTexture:t sourceSlice:s sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(t.width, t.height, 1)
                       toBuffer:b destinationOffset:s * img destinationBytesPerRow:row destinationBytesPerImage:img];
    }
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
}
// Compares the readback (slice-major rgba16f) with expected halves; prints the first mismatches.
static unsigned compare(const char *what, const uint16_t *got, const uint16_t *want, size_t n, NSUInteger w, NSUInteger h) {
    unsigned bad = 0;
    for (size_t i = 0; i < n; i++) if (got[i] != want[i]) {
        if (bad++ < 6) { const size_t t = i / 4, s = t / (w * h), y = t % (w * h) / w, x = t % w;
            printf("  %s mismatch slice %zu (%zu,%zu).%c: got %g want %g\n", what, s, x, y, "rgba"[i % 4], h2f(got[i]), h2f(want[i])); }
    }
    printf("%s: %zu texels, %u component(s) differ\n", what, n / 4, bad);
    return bad;
}
static id<MTLComputePipelineState> pipeline(id<MTLLibrary> lib, NSString *name) {
    NSError *err = nil; id<MTLFunction> f = [lib newFunctionWithName:name];
    if (!f) { printf("%s: not in the library\n", name.UTF8String); return nil; }
    id<MTLComputePipelineState> p = [gDev newComputePipelineStateWithFunction:f error:&err];
    if (!p) printf("%s: pipeline failed: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return p;
}
static void dispatch(id<MTLComputePipelineState> p, NSArray<id<MTLTexture>> *tex, NSArray<id<MTLBuffer>> *buf, MTLSize grid, MTLSize tg) {
    id<MTLCommandBuffer> cb = [gQ commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:p];
    for (NSUInteger i = 0; i < tex.count; i++) [e setTexture:tex[i] atIndex:i];
    for (NSUInteger i = 0; i < buf.count; i++) [e setBuffer:buf[i] offset:0 atIndex:i];
    [e dispatchThreads:grid threadsPerThreadgroup:tg]; [e endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) printf("  command buffer status %ld error %s\n", (long)cb.status, cb.error.localizedDescription.UTF8String ?: "-");
}

// ---- #624 stage 5: present loop ----------------------------------------------------------------------------------
static os_unfair_lock gLoopLock = OS_UNFAIR_LOCK_INIT;
static struct {
    unsigned long total, before, after, after_target, texel_pass_after, texel_pass_before, texel_fail, nil_cb, errored;
    int texel_check, have_error, have_after; uint64_t t0, t_err, t_last; double ms_to_after, seconds;
} gL;
static NSMutableArray<NSDictionary *> *gErrored;
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }
// device.recovered from this process's route counter file (NVMTLShaderRoute.m: NVMTL_ROUTE_STATS_DIR/.nvmtl-route.
// <program>.<uid>, else the log's directory), only when the file's pid= line is this process; -1 when not there.
static long long route_recovered(void) {
    char name[160], p[64]; size_t i = 0;
    for (const char *q = getprogname(); q && *q && i < sizeof p - 1; q++)
        p[i++] = (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') || *q == '.' || *q == '-' || *q == '_' ? *q : '_';
    p[i] = 0;
    snprintf(name, sizeof name, ".nvmtl-route.%s.%u", p, (unsigned)geteuid());
    NSMutableArray<NSString *> *dirs = [NSMutableArray arrayWithObject:@"/private/var/tmp/BigSurfShaderSpool"];
    const char *lp = getenv("NVMTL_LOG_PATH");
    if (lp && strrchr(lp, '/')) [dirs addObject:[@(lp) stringByDeletingLastPathComponent]];
    for (NSString *d in dirs) {
        NSString *t = [NSString stringWithContentsOfFile:[d stringByAppendingPathComponent:@(name)] encoding:NSUTF8StringEncoding error:nil];
        if (!t) continue;
        long long pid = -1, rec = 0;
        for (NSString *line in [t componentsSeparatedByString:@"\n"]) {
            if ([line hasPrefix:@"pid="]) pid = [line substringFromIndex:4].longLongValue;
            else if ([line hasPrefix:@"device.recovered="]) rec = [line substringFromIndex:17].longLongValue;
        }
        if (pid == getpid()) return rec;   // the line is written only when nonzero
    }
    return -1;
}
// Prints the JSON line; result "pass", "fail", "no-error" or "watchdog". Called with gLoopLock held.
static int loop_report(const char *why, int read_route) {
    int ok_codes = gL.errored > 0;
    for (NSDictionary *e in gErrored) { const long c = [e[@"code"] longValue]; if (c != 1 && c != 2) ok_codes = 0; }
    const char *res = why ? why : !gL.have_error ? "no-error"
        : ok_codes && gL.after == gL.after_target && !gL.nil_cb && !gL.texel_fail ? "pass" : "fail";
    NSMutableDictionary *o = [@{ @"probe": @"tex-array-half-probe", @"mode": @"present-loop", @"pid": @(getpid()),
        @"route": @(getenv("NVMTL_SHADER_COMPILER") ?: "(unset)"), @"seconds": @(gL.seconds),
        @"elapsed_ms": @((double)(now_ns() - gL.t0) / 1e6), @"frames_total": @(gL.total),
        @"frames_before_error": @(gL.before), @"texel_pass_before": @(gL.texel_pass_before),
        @"errored_count": @(gL.errored), @"errored": gErrored ?: @[],
        @"frames_after": @(gL.after), @"frames_after_target": @(gL.after_target),
        @"texel_check": gL.texel_check ? @YES : @NO, @"texel_pass_after": @(gL.texel_pass_after), @"texel_fail": @(gL.texel_fail),
        @"nil_command_buffers": @(gL.nil_cb), @"result": @(res) } mutableCopy];
    o[@"ms_first_error_to_first_after"] = gL.have_after ? (id)@(gL.ms_to_after) : (id)[NSNull null];
    if (read_route) { const long long r = route_recovered(); if (r >= 0) o[@"device_recovered"] = @(r); }
    NSData *j = [NSJSONSerialization dataWithJSONObject:o options:NSJSONWritingSortedKeys error:nil];
    printf("%.*s\n", (int)j.length, (const char *)j.bytes); fflush(stdout);
    return !strcmp(res, "pass") ? 0 : !strcmp(res, "no-error") ? 5 : !strcmp(res, "watchdog") ? 3 : 1;
}
static int present_loop(double seconds, unsigned long after_target, unsigned interval_ms, int texel_check) {
    const NSUInteger S = 32; const size_t bytes = S * S * 4;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:S height:S mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [gDev newTextureWithDescriptor:td];
    id<MTLBuffer> rb = [gDev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!target || !rb) { printf("no target\n"); return 4; }
    gErrored = [NSMutableArray array];
    gL.seconds = seconds; gL.after_target = after_target; gL.texel_check = texel_check; gL.t0 = gL.t_last = now_ns();
    dispatch_source_t wd = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
    dispatch_source_set_timer(wd, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(wd, ^{
        os_unfair_lock_lock(&gLoopLock);
        if (now_ns() - gL.t_last > 20 * NSEC_PER_SEC) {
            printf("WATCHDOG: no finished frame within 20 s\n"); loop_report("watchdog", 0); _exit(3); }
        os_unfair_lock_unlock(&gLoopLock);
    });
    dispatch_resume(wd);
    printf("present loop: pid %d, %.0f s, %lu frames after the first error, %u ms per frame, texel check %s\n",
           getpid(), seconds, after_target, interval_ms, texel_check ? "on" : "off");
    fflush(stdout);
    int ready = 0;
    for (unsigned long k = 0;; k++) {
        const uint64_t start = now_ns();
        if ((double)(start - gL.t0) / 1e9 >= seconds) break;
        @autoreleasepool {
            const uint8_t r = (uint8_t)(k * 3 + 1), g = (uint8_t)(k * 7 + 2), b = (uint8_t)(k * 11 + 3);
            id<MTLCommandBuffer> cb = [gQ commandBuffer];
            if (!cb) { os_unfair_lock_lock(&gLoopLock); gL.nil_cb++; os_unfair_lock_unlock(&gLoopLock);
                       printf("frame %lu: commandBuffer returned nil\n", k); break; }
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(r / 255.0, g / 255.0, b / 255.0, 1.0);
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(S, S, 1)
                      toBuffer:rb destinationOffset:0 destinationBytesPerRow:S * 4 destinationBytesPerImage:bytes];
            [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            const uint64_t t = now_ns();
            int texel_ok = 1;
            if (cb.status == MTLCommandBufferStatusCompleted && texel_check) {
                const uint8_t *px = rb.contents;
                for (size_t i = 0; i < S * S && texel_ok; i++)
                    texel_ok = px[i * 4] == b && px[i * 4 + 1] == g && px[i * 4 + 2] == r && px[i * 4 + 3] == 255;
                if (!texel_ok) printf("frame %lu: texel mismatch, (0,0) BGRA %u %u %u %u, want %u %u %u 255\n", k,
                                      px[0], px[1], px[2], px[3], b, g, r);
            }
            os_unfair_lock_lock(&gLoopLock);
            gL.t_last = t; gL.total++;
            if (cb.status == MTLCommandBufferStatusCompleted) {
                if (!texel_ok) gL.texel_fail++;
                if (!gL.have_error) { gL.before++; gL.texel_pass_before += texel_check && texel_ok; }
                else {
                    if (!gL.have_after) { gL.have_after = 1; gL.ms_to_after = (double)(t - gL.t_err) / 1e6; }
                    gL.after++; gL.texel_pass_after += texel_check && texel_ok;
                }
            } else {
                NSError *err = cb.error;
                gL.errored++;
                if (gErrored.count < 32)
                    [gErrored addObject:@{ @"frame": @(k), @"status": @(cb.status), @"code": @(err ? err.code : -1),
                                           @"domain": err.domain ?: @"", @"description": err.localizedDescription ?: @"",
                                           @"after_first_error_ms": @(gL.have_error ? (double)(t - gL.t_err) / 1e6 : 0.0) }];
                if (!gL.have_error) { gL.have_error = 1; gL.t_err = t; }
                printf("frame %lu: status %ld code %ld \"%s\"\n", k, (long)cb.status, err ? (long)err.code : -1L,
                       err.localizedDescription.UTF8String ?: "-");
            }
            const int done = gL.have_error && gL.after >= gL.after_target;
            os_unfair_lock_unlock(&gLoopLock);
            if (!ready && cb.status == MTLCommandBufferStatusCompleted) { ready = 1; printf("READY pid=%d\n", getpid()); fflush(stdout); }
            if (done) break;
        }
        const uint64_t spent = now_ns() - start, want = (uint64_t)interval_ms * NSEC_PER_MSEC;
        if (spent < want) usleep((useconds_t)((want - spent) / 1000));
    }
    dispatch_source_cancel(wd);
    if (gL.have_error) usleep(1200000);   // the route counter file is rewritten at most once a second (NVMTL_ROUTE_STATS_PERIOD_NS)
    os_unfair_lock_lock(&gLoopLock);
    const int rc = loop_report(NULL, 1);
    os_unfair_lock_unlock(&gLoopLock);
    return rc;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *libPath = "/System/Library/PrivateFrameworks/Espresso.framework/Versions/Current/Resources/default.metallib", *which = "both";
        NSUInteger W = 76, H = 76, S = 8, tx = 8, ty = 8;
        const char *bundle = NULL; double loopSeconds = 0; unsigned long framesAfter = 60; unsigned intervalMs = 16; int texelCheck = 1;
        for (int i = 1; i + 1 < argc; i += 2) {
            if (!strcmp(argv[i], "--library")) libPath = argv[i + 1];
            else if (!strcmp(argv[i], "--present-loop")) loopSeconds = strtod(argv[i + 1], NULL);
            else if (!strcmp(argv[i], "--frames-after")) framesAfter = strtoul(argv[i + 1], NULL, 10);
            else if (!strcmp(argv[i], "--interval-ms")) intervalMs = (unsigned)strtoul(argv[i + 1], NULL, 10);
            else if (!strcmp(argv[i], "--texel-check")) texelCheck = strcmp(argv[i + 1], "off") != 0;
            else if (!strcmp(argv[i], "--bundle")) bundle = argv[i + 1];
            else if (!strcmp(argv[i], "--width")) W = strtoul(argv[i + 1], NULL, 10);
            else if (!strcmp(argv[i], "--height")) H = strtoul(argv[i + 1], NULL, 10);
            else if (!strcmp(argv[i], "--slices")) S = strtoul(argv[i + 1], NULL, 10);
            else if (!strcmp(argv[i], "--tg")) { unsigned a, b; if (sscanf(argv[i + 1], "%ux%u", &a, &b) == 2) { tx = a; ty = b; } }
            else if (!strcmp(argv[i], "--kernel")) which = argv[i + 1];
            else { fprintf(stderr, "unknown argument %s\n", argv[i]); return 2; }
        }
        if (argc % 2 == 0) { fprintf(stderr, "argument %s needs a value\n", argv[argc - 1]); return 2; }
        if (!W || !H || !S || !tx || !ty) { fprintf(stderr, "sizes must be positive\n"); return 2; }
        if (bundle) {   // host: the plugin over the xe noop shim, as tests/QueueBanFrameTests.m
            if (!dlopen(bundle, RTLD_NOW)) { printf("dlopen: %s\n", dlerror()); return 4; }
            Class D = NSClassFromString(@"BigSurfMTLDevice");
            if (!D) { printf("no BigSurfMTLDevice\n"); return 4; }
            gDev = class_createInstance(D, 0);   // never initialised: no accelerator port
        } else gDev = MTLCreateSystemDefaultDevice();
        if (loopSeconds > 0) {
            gQ = [gDev newCommandQueue];
            if (!gDev || !gQ) { printf("no Metal device\n"); return 4; }
            printf("device %s\n", bundle ? "BigSurfMTLDevice (uninitialised)" : gDev.name.UTF8String);
            const int rc = present_loop(loopSeconds, framesAfter, intervalMs, texelCheck);
            fflush(stdout);
            exit(rc);   // exit, not _exit: the shim writes its report and the plugin its route counters at exit
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            printf("WATCHDOG: no completion within 20 s - the GPU job did not end\n"); fflush(stdout); _exit(3); });
        const char *route = getenv("NVMTL_SHADER_COMPILER");
        printf("route NVMTL_SHADER_COMPILER=%s, %lux%lu x %lu slices, threadgroup %lux%lu, library %s\n", route ?: "(unset)",
               (unsigned long)W, (unsigned long)H, (unsigned long)S, (unsigned long)tx, (unsigned long)ty, libPath);
        gQ = [gDev newCommandQueue];
        if (!gDev || !gQ) { printf("no Metal device\n"); return 4; }
        printf("device %s\n", gDev.name.UTF8String);
        NSError *err = nil; id<MTLLibrary> lib = [gDev newLibraryWithURL:[NSURL fileURLWithPath:@(libPath)] error:&err];
        if (!lib) { printf("library: %s\n", err.localizedDescription.UTF8String); return 4; }
        const size_t n = W * H * S * 4; unsigned bad = 0;
        uint16_t *want = calloc(n, 2);
        id<MTLBuffer> rb = [gDev newBufferWithLength:n * 2 options:MTLResourceStorageModeShared];
        if (!strcmp(which, "mulc") || !strcmp(which, "both")) {
            id<MTLComputePipelineState> p = pipeline(lib, @"TARR_elementwise_mulc_f16_pack4"); if (!p) return 4;
            id<MTLTexture> src = arrayTexture(W, H, S), dst = arrayTexture(W, H, S);
            id<MTLBuffer> up = [gDev newBufferWithLength:n * 2 options:MTLResourceStorageModeShared];
            uint16_t *u = up.contents;
            for (size_t i = 0; i < n; i++) {   // exact halves in [-8, 8): quarters; times 0.5, then relu
                const float v = (float)((int)(i * 37 % 64) - 32) * 0.25f;
                u[i] = f2h(v); want[i] = f2h(fmaxf(v * 0.5f, 0.0f));
            }
            blitSlices(src, up, YES);
            uint8_t params[52] = { 0 }; const int32_t one = 1, s32 = (int32_t)S, w32 = (int32_t)W, h32 = (int32_t)H; const float c = 0.5f;
            memcpy(params + 4, &one, 4); memcpy(params + 8, &c, 4);                       // relu on, constant 0.5
            memcpy(params + 28, &one, 4); memcpy(params + 32, &s32, 4);                   // z bound = 1 x S
            memcpy(params + 36, &w32, 4); memcpy(params + 40, &h32, 4);
            id<MTLBuffer> pb = [gDev newBufferWithBytes:params length:sizeof params options:MTLResourceStorageModeShared];
            dispatch(p, @[dst, src], @[pb], MTLSizeMake(W, H, S), MTLSizeMake(tx, ty, 1));
            blitSlices(dst, rb, NO);
            bad += compare("TARR_elementwise_mulc_f16_pack4", rb.contents, want, n, W, H);
        }
        if (!strcmp(which, "write") || !strcmp(which, "both")) {
            id<MTLComputePipelineState> p = pipeline(lib, @"write_tex2darray_4h_unpacked"); if (!p) return 4;
            id<MTLTexture> dst = arrayTexture(W, H, S);
            const size_t planes = 4 * S, plane = W * H;
            id<MTLBuffer> fb = [gDev newBufferWithLength:planes * plane * 4 options:MTLResourceStorageModeShared];
            float *f = fb.contents;
            for (size_t ch = 0; ch < planes; ch++) for (size_t i = 0; i < plane; i++) {
                const float v = (float)((int)((ch * 131 + i * 7) % 512) - 256) * 0.125f;
                f[ch * plane + i] = v;
                want[((ch / 4) * plane + i) * 4 + ch % 4] = f2h(v);
            }
            const int32_t params[10] = { (int32_t)W, (int32_t)H, (int32_t)planes, (int32_t)S, 1, (int32_t)W, (int32_t)plane,
                                         (int32_t)(planes * plane), 0, 0 };
            id<MTLBuffer> pb = [gDev newBufferWithBytes:params length:sizeof params options:MTLResourceStorageModeShared];
            dispatch(p, @[dst], @[fb, pb], MTLSizeMake(W, H, S), MTLSizeMake(tx, ty, 1));
            blitSlices(dst, rb, NO);
            bad += compare("write_tex2darray_4h_unpacked", rb.contents, want, n, W, H);
        }
        free(want);
        printf(bad ? "RESULT mismatch\n" : "RESULT match\n");
        return bad ? 1 : 0;
    }
}
