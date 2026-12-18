// Xe2 compression for render targets (#716): which textures the plugin puts on ANV's compressed memory type
// (plugin/nvmtl_mem_model.h nvmtl_mm_tex_compressed, nvmtl_vk.c nvmtl_image_memtype) and what a render pass's Clear
// of such a target becomes. The bundle is loaded as TexBucketTests loads it, over the xe noop shim, with an
// uninitialised BigSurfMTLDevice; the ICD must be built with Mesa patch 9012 (the compressed type exists).
//   on   Core Animation's 5K offscreen target, a Private 5120x2880 RGBA16Unorm render target, takes compressed memory
//        (118 MB of it), and so do a Shared render target (parked like a Private one on unified memory) and a target
//        of another size that reuses parked memory of its bucket. A depth texture, a multisample target, a
//        ShaderWrite target and a texture that is no render target do not. Two passes clear the 5K target whole, to
//        zero and to opaque red: ANV's batches, decoded by Mesa (INTEL_DEBUG=bat), set Render Target Fast Clear Enable
//        in 3DSTATE_PS for both and the image keeps its CCS.
//   off  (NVMTL_CCS=0, the comparison switch) no image takes compressed memory, ANV drops the 5K target's CCS at bind
//        and both clears are rectangles drawn over the whole target.
//
// Build: xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/CcsTypeTests.m \
//          -o CcsTypeTests -framework Foundation -framework Metal
// Run (one process per case; with and without NVMTL_OPT=0xfff, which turns memory by size bucket on):
//   ENV="MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1"
//   env $ENV ./CcsTypeTests <bundle>/Contents/MacOS/BigSurfMTLDriver on
//   env $ENV NVMTL_CCS=0 ./CcsTypeTests <bundle>/Contents/MacOS/BigSurfMTLDriver off
// Prints one JSON line; exits 0 when every check holds. The process's stderr goes to a temporary file while the
// bundle runs, because that is where Mesa writes its decoded batches, and is read back for the checks.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
static FILE *report;   // the real stderr; fd 2 is the capture file
#define CHECK(c) do { if (!(c)) { fprintf(report, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static void (*ccs_counts)(uint64_t[2]);

static id<MTLTexture> texture(MTLPixelFormat f, NSUInteger w, NSUInteger h, MTLTextureUsage usage, MTLStorageMode storage, NSUInteger samples) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
    d.storageMode = storage;
    d.usage = usage;
    if (samples > 1) { d.textureType = MTLTextureType2DMultisample; d.sampleCount = samples; }
    return [dev newTextureWithDescriptor:d];
}
// Images given compressed memory, and their bytes, by making one texture.
static uint64_t made(id<MTLTexture> __strong *out, uint64_t *bytes, MTLPixelFormat f, NSUInteger w, NSUInteger h, MTLTextureUsage usage,
                     MTLStorageMode storage, NSUInteger samples) {
    uint64_t a[2], b[2];
    ccs_counts(a);
    *out = texture(f, w, h, usage, storage, samples);
    CHECK(*out != nil);
    ccs_counts(b);
    if (bytes) *bytes = b[1] - a[1];
    return b[0] - a[0];
}
static void clear_pass(id<MTLTexture> t, MTLClearColor colour) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = colour;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
}
static unsigned count(NSString *text, NSString *needle) {
    unsigned n = 0;
    for (NSRange r = [text rangeOfString:needle]; r.location != NSNotFound;
         r = [text rangeOfString:needle options:0 range:NSMakeRange(NSMaxRange(r), text.length - NSMaxRange(r))]) n++;
    return n;
}

int main(int argc, char **argv) {
    if (argc < 3 || (strcmp(argv[2], "on") && strcmp(argv[2], "off"))) { fprintf(stderr, "usage: CcsTypeTests <BigSurfMTLDriver> on|off\n"); return 2; }
    const int on = !strcmp(argv[2], "on");
    char capture[] = "/tmp/ccs-type-tests.XXXXXX";
    const int cfd = mkstemp(capture);
    if (cfd < 0) { perror("mkstemp"); return 3; }
    report = fdopen(dup(2), "w");
    setenv("INTEL_DEBUG", "bat,perf", 1);   // read by the ICD when the bundle loads it
    dup2(cfd, 2);
    const MTLTextureUsage rt = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    uint64_t n5k = 0, bytes5k = 0, nshared = 0, nbucket = 0, ndepth = 0, nms = 0, nwrite = 0, nplain = 0, total[2] = { 0, 0 };
    @autoreleasepool {
        if (!dlopen(argv[1], RTLD_NOW)) { fprintf(report, "dlopen: %s\n", dlerror()); return 3; }
        ccs_counts = dlsym(RTLD_DEFAULT, "nvmtl_vk_ccs_counts");
        Class D = NSClassFromString(@"BigSurfMTLDevice");
        if (!ccs_counts || !D) { fprintf(report, "no nvmtl_vk_ccs_counts / BigSurfMTLDevice\n"); return 3; }
        dev = class_createInstance(D, 0);   // never initialised: no accelerator port
        queue = [dev newCommandQueue];
        if (!queue) { fprintf(report, "no queue (Vulkan backend down?)\n"); return 3; }
        id<MTLTexture> t5k, shared, bucket, depth, ms, write, plain;
        n5k = made(&t5k, &bytes5k, MTLPixelFormatRGBA16Unorm, 5120, 2880, rt, MTLStorageModePrivate, 1);
        nshared = made(&shared, NULL, MTLPixelFormatBGRA8Unorm, 640, 480, rt, MTLStorageModeShared, 1);
        ndepth = made(&depth, NULL, MTLPixelFormatDepth32Float, 1024, 1024, rt, MTLStorageModePrivate, 1);
        nms = made(&ms, NULL, MTLPixelFormatBGRA8Unorm, 1024, 1024, MTLTextureUsageRenderTarget, MTLStorageModePrivate, 4);
        nwrite = made(&write, NULL, MTLPixelFormatRGBA8Unorm, 1024, 1024, rt | MTLTextureUsageShaderWrite, MTLStorageModePrivate, 1);
        nplain = made(&plain, NULL, MTLPixelFormatRGBA8Unorm, 1024, 1024, MTLTextureUsageShaderRead, MTLStorageModePrivate, 1);
        clear_pass(t5k, MTLClearColorMake(0, 0, 0, 0));
        clear_pass(t5k, MTLClearColorMake(1, 0, 0, 1));
        // A target of another key, after one of its bucket died: with memory by size bucket it takes that memory.
        shared = nil;
        nbucket = made(&bucket, NULL, MTLPixelFormatBGRA8Unorm, 641, 480, rt, MTLStorageModePrivate, 1);
        clear_pass(bucket, MTLClearColorMake(0, 0, 0, 0));
        ccs_counts(total);
    }
    fflush(stderr);
    NSString *log = [[NSString alloc] initWithData:[NSData dataWithContentsOfFile:@(capture)] encoding:NSUTF8StringEncoding] ?: @"";
    unlink(capture);
    const unsigned fast = count(log, @"Render Target Fast Clear Enable: true"), slow = count(log, @"Render Target Fast Clear Enable: false");
    const unsigned dropped = count(log, @"BO lacks CCS support");
    CHECK(log.length > 0);
    CHECK(ndepth == 0 && nms == 0 && nwrite == 0 && nplain == 0);
    if (on) {
        CHECK(n5k == 1 && bytes5k >= 5120ull * 2880 * 8);
        CHECK(nshared == 1 && nbucket == 1);
        CHECK(total[0] == 3);
        CHECK(fast == 3 && slow == 0);   // the 5K target twice, the bucket target once
    } else {
        CHECK(n5k == 0 && bytes5k == 0 && nshared == 0 && nbucket == 0 && total[0] == 0);
        CHECK(fast == 0 && slow == 3);
        CHECK(dropped >= 1);
    }
    printf("{\"case\": \"%s\", \"compressed\": {\"5k\": %llu, \"5k_bytes\": %llu, \"shared\": %llu, \"bucket\": %llu, \"depth\": %llu, "
           "\"multisample\": %llu, \"shader_write\": %llu, \"no_render_target\": %llu, \"images\": %llu}, \"fast_clears\": %u, "
           "\"rectangle_clears\": %u, \"ok\": %s}\n", argv[2], n5k, bytes5k, nshared, nbucket, ndepth, nms, nwrite, nplain,
           (unsigned long long)total[0], fast, slow, failures ? "false" : "true");
    fprintf(report, "%s: %s\n", argv[2], failures ? "FAILED" : "ok");
    fflush(stdout); fflush(report);
    _exit(failures ? 1 : 0);   // the uninitialised device must not reach its dealloc
}
