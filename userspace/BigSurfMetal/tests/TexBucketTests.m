// #922 SM2: Private render targets take their memory by size bucket (bigsurf-metal-opt 0x800, nvmtl_tex_park.h).
// The bundle is loaded as SurfaceLifetimeTests loads it, over the xe noop shim, with an uninitialised BigSurfMTLDevice.
// A compositor-like workload makes three Private render targets per frame whose sizes change every frame (Stage
// Manager's offscreen targets follow the windows), clears and stores each in one render pass, commits, waits and lets
// them go, for 30 frames; each frame also makes a fourth target whose first use is a blit read.
//   on   (NVMTL_OPT=0xfff) after the first frame no image memory from the kernel at all: every target takes a parked
//        image's memory of its bucket. The read-first target is marked and its first use records the clear in the
//        command buffer, which gives it a layout; a target the pass clears whole records no clear.
//   off  (NVMTL_OPT=0x7ff) every frame takes its memory from the kernel, as before the stage.
//   cycle (NVMTL_OPT=0xfff, #922 SM2b) the Surface pattern of run 1121c: seven Stage Manager switches alternate between
//        two window sets; each switch holds 36 window-sized targets (4.4-10.7 MB, buckets 6-12 MB, about 330 MB of
//        bucket memory) live at once and lets them go when it ends. The two sets have different keys, so the second
//        set lives on bucket reuse. After both sets have been seen no switch takes memory from the kernel and nothing
//        is evicted: the park's byte cap (256 MB before SM2b) no longer drops the buckets the next switch needs.
//   scenes (NVMTL_OPT=0xfff, #970) the WindowServer pattern of run 1121h (Stage Manager + Mission Control): eight
//        window scenes alternate between two sets; each makes 290 render targets of distinct sizes (64-1220 x 64 or
//        x 80, 16-390 KB, about 60 MB) live at once and drops them when it ends. With the 128-entry park every scene
//        evicted most of the last one's targets and took as many from the kernel; from the third scene on there is
//        no kernel allocation and no eviction.
//   classes (NVMTL_OPT=0xfff, #970) what each kernel allocation was (nvmtl_vk_kmem_class_take, the cpu: line's
//        readout): the first memory of a bucket, more of a bucket live at once than it ever had (growth), memory a
//        bucket takes back after the park dropped some (again, here by the park's 4096-entry cap), a depth texture and
//        a texture that is no render target (never parked), and a render target above 64 MB (own size: its own key
//        takes it from the park, a different key of the same size does not). The classes add up to the allocations.
//   age  (NVMTL_OPT=0xfff NVMTL_TEX_PARK_AGE_MS=500, #978) an ordinary process: three parked targets are older than the
//        age 0.9 s later, so the next texture of their key expires them and takes its memory from the kernel (class
//        again).
//   keep (same environment, #978) the compositor (the process names itself WindowServer before the bundle loads): the
//        same three are not expired and the next texture takes one. The byte cap still holds there: 1 GB and more of
//        4K targets, parked and never aged out, evict the oldest until the park is under 1 GB.
//   same (NVMTL_OPT=0xfff, #1055) the compositor makes a render target of one descriptor every frame and lets it go:
//        from the second frame on, the new texture holds the parked image itself (same VkImage and memory), no image
//        is created and none taken from the kernel, and the census of live images stays at one. Run without
//        bigsurf-gpu-stats in the host's boot-args, as everyday Surface boots run: the park-hit statistics sit on
//        the same branch, and a hit that also makes an image leaks the taken one with its memory.
//   pressure (NVMTL_OPT=0xfff, #978) the memory-pressure handler's body (nvmtl_vk_tex_park_pressure): a warning leaves
//        at most half the byte cap and takes the oldest first (100 small targets, then the oldest 4K ones), the memory
//        returns to the kernel and comes back as class again; a critical one empties the park; the park parks and
//        serves afterwards.
//
// Build: xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/TexBucketTests.m \
//          -o TexBucketTests -framework Foundation -framework Metal
// Run (one process per case):
//   ENV="MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1"
//   env $ENV NVMTL_OPT=0xfff ./TexBucketTests <bundle>/Contents/MacOS/BigSurfMTLDriver on
//   env $ENV NVMTL_OPT=0x7ff ./TexBucketTests <bundle>/Contents/MacOS/BigSurfMTLDriver off
//   env $ENV NVMTL_OPT=0xfff ./TexBucketTests <bundle>/Contents/MacOS/BigSurfMTLDriver cycle
//   env $ENV NVMTL_OPT=0xfff ./TexBucketTests <bundle>/Contents/MacOS/BigSurfMTLDriver scenes
//   env $ENV NVMTL_OPT=0xfff ./TexBucketTests <bundle>/Contents/MacOS/BigSurfMTLDriver classes
//   env $ENV NVMTL_OPT=0xfff NVMTL_TEX_PARK_AGE_MS=500 ./TexBucketTests <bundle>/Contents/MacOS/BigSurfMTLDriver age
//   env $ENV NVMTL_OPT=0xfff NVMTL_TEX_PARK_AGE_MS=500 ./TexBucketTests <bundle>/Contents/MacOS/BigSurfMTLDriver keep
//   env $ENV NVMTL_OPT=0xfff ./TexBucketTests <bundle>/Contents/MacOS/BigSurfMTLDriver pressure
//   env $ENV NVMTL_OPT=0xfff ./TexBucketTests <bundle>/Contents/MacOS/BigSurfMTLDriver same
// Prints one JSON line; exits 0 when every check holds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../plugin/nvmtl_vk.h"

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static void (*kmem_take)(uint64_t[4]);
static void (*park_counts)(uint64_t[8]);

static nvk_image *nvi(id<MTLTexture> t) { return ((nvk_image *(*)(id, SEL))objc_msgSend)(t, sel_registerName("nvi")); }
static id<MTLTexture> target(NSUInteger w, NSUInteger h) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    return [dev newTextureWithDescriptor:d];
}

// Sizes in three buckets (about 160 KB, 3.3 MB and 8.4 MB) that stay in their bucket while the width grows by 29.
static const NSUInteger W[3] = { 200, 1000, 1800 }, H[3] = { 150, 800, 1100 };
enum { FRAMES = 30 };

static int run(int on) {
    uint64_t km[4], pc0[8], pc1[8];
    kmem_take(km);
    unsigned long long kern[FRAMES], reused[FRAMES];
    unsigned read_marked = 0, read_cleared = 0, read_laid_out = 0, whole_clears = 0;
    for (unsigned f = 0; f < FRAMES; f++) {
        @autoreleasepool {
            id<MTLBuffer> out = [dev newBufferWithLength:4 * 4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLTexture> t[3];
            for (unsigned k = 0; k < 3; k++) {
                t[k] = target(W[k] + f, H[k]);
                CHECK(t[k] != nil);
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = t[k];
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e endEncoding];
            }
            // The fourth: read before anything writes it. Its size is the second's, one row taller, so it never takes
            // its own key's parked image but always its bucket's.
            park_counts(pc0);
            id<MTLTexture> r = target(W[1] + f, H[1] + 1);
            const int marked = r && nvi(r)->park_dirty != 0;
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromTexture:r sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(2, 2, 1)
                      toBuffer:out destinationOffset:0 destinationBytesPerRow:8 destinationBytesPerImage:16];
            [b endEncoding];
            park_counts(pc1);
            if (marked) read_marked++;
            if (marked && !nvi(r)->park_dirty && pc1[5] == pc0[5] + 1) read_cleared++;
            if (marked && nvi(r)->layout != 0 /* VK_IMAGE_LAYOUT_UNDEFINED */) read_laid_out++;
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) fprintf(stderr, "frame %u: status %ld error %s\n", f, (long)cb.status, cb.error.description.UTF8String ?: "-");
            CHECK(cb.status == MTLCommandBufferStatusCompleted);
        }
        kmem_take(km);
        kern[f] = km[0]; reused[f] = km[3];
    }
    park_counts(pc1);
    whole_clears = (unsigned)(pc1[5] + pc1[6] + pc1[7]) - read_cleared;
    unsigned long long kern_after = 0, reused_after = 0;
    for (unsigned f = 1; f < FRAMES; f++) { kern_after += kern[f]; reused_after += reused[f]; }
    if (on) {
        CHECK(kern[0] == 4);                          // the first frame takes every target's memory from the kernel
        CHECK(kern_after == 0);                       // then none: each target gets a parked image's memory
        CHECK(reused_after == 4ull * (FRAMES - 1));
        CHECK(read_marked == FRAMES - 1);             // a target over reused memory is marked ...
        CHECK(read_cleared == FRAMES - 1);            // ... and its first use records its clear in the buffer
        CHECK(read_laid_out == FRAMES - 1);
        CHECK(whole_clears == 0);                     // a pass that clears its target whole needs no clear
    } else {
        CHECK(kern_after == 4ull * (FRAMES - 1));     // off: every frame allocates, as before
        CHECK(reused_after == 0 && read_marked == 0);
    }
    printf("{\"case\":\"%s\",\"kernel_first\":%llu,\"kernel_after\":%llu,\"reused_after\":%llu,\"read_marked\":%u,"
           "\"read_cleared\":%u,\"whole_clears\":%u,\"parked\":%llu,\"evicted\":%llu,\"kernel_by_frame\":[", on ? "on" : "off",
           kern[0], kern_after, reused_after, read_marked, read_cleared, whole_clears, pc1[0], pc1[2]);
    for (unsigned f = 0; f < FRAMES; f++) printf("%s%llu", f ? "," : "", kern[f]);
    printf("]}\n");
    return 0;
}

enum { SWITCHES = 7, PER_SWITCH = 36 };
static int cycle(void) {
    uint64_t km[4], pc0[8], pc1[8];
    unsigned long long kern[SWITCHES], reused[SWITCHES], evicted[SWITCHES];
    kmem_take(km);
    for (unsigned s = 0; s < SWITCHES; s++) {
        park_counts(pc0);
        @autoreleasepool {
            NSMutableArray *live = [NSMutableArray array];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (unsigned k = 0; k < PER_SWITCH; k++) {
                // set A (even switches) and set B (odd): different sizes, so B never hits A's keys, only its buckets
                id<MTLTexture> t = target(1000 + 40 * k + (s & 1) * 20, 1100 - (s & 1) * 10);
                CHECK(t != nil);
                if (!t) continue;
                [live addObject:t];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = t;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e endEncoding];
            }
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted);
            [live removeAllObjects];   // the switch ends: its targets go to the park
        }
        kmem_take(km);
        park_counts(pc1);
        kern[s] = km[0]; reused[s] = km[3]; evicted[s] = pc1[2] - pc0[2];
    }
    unsigned long long kern_late = 0, ev_all = 0;
    for (unsigned s = 2; s < SWITCHES; s++) kern_late += kern[s];
    for (unsigned s = 0; s < SWITCHES; s++) ev_all += evicted[s];
    CHECK(kern[0] == PER_SWITCH);        // the first switch takes every target from the kernel
    CHECK(reused[1] > 0);                 // the second set takes the first set's memory by bucket
    CHECK(kern_late == 0);                // after both sets: no kernel allocation in any switch
    CHECK(ev_all == 0);                   // and the park dropped nothing
    printf("{\"case\":\"cycle\",\"kernel_by_switch\":[");
    for (unsigned s = 0; s < SWITCHES; s++) printf("%s%llu", s ? "," : "", kern[s]);
    printf("],\"reused_by_switch\":[");
    for (unsigned s = 0; s < SWITCHES; s++) printf("%s%llu", s ? "," : "", reused[s]);
    printf("],\"evicted_by_switch\":[");
    for (unsigned s = 0; s < SWITCHES; s++) printf("%s%llu", s ? "," : "", evicted[s]);
    printf("]}\n");
    return 0;
}

enum { SCENES = 8, PER_SCENE = 290 };
static int scenes(void) {
    uint64_t km[4], pc0[8], pc1[8];
    unsigned long long kern[SCENES], reused[SCENES], evicted[SCENES];
    kmem_take(km);
    for (unsigned s = 0; s < SCENES; s++) {
        park_counts(pc0);
        @autoreleasepool {
            NSMutableArray *live = [NSMutableArray array];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (unsigned k = 0; k < PER_SCENE; k++) {
                id<MTLTexture> t = target(64 + 4 * k, 64 + (s & 1) * 16);   // two scenes of distinct sizes each
                CHECK(t != nil);
                if (!t) continue;
                [live addObject:t];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = t;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e endEncoding];
            }
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted);
            [live removeAllObjects];   // the scene ends: its targets go to the park
        }
        kmem_take(km);
        park_counts(pc1);
        kern[s] = km[0]; reused[s] = km[3]; evicted[s] = pc1[2] - pc0[2];
    }
    unsigned long long kern_late = 0, ev_late = 0;
    for (unsigned s = 2; s < SCENES; s++) { kern_late += kern[s]; ev_late += evicted[s]; }
    CHECK(kern[0] == PER_SCENE);   // the first scene takes every target from the kernel
    CHECK(kern_late == 0);         // from the third scene on: no kernel allocation
    CHECK(ev_late == 0);           // and nothing evicted
    printf("{\"case\":\"scenes\",\"kernel_by_scene\":[");
    for (unsigned s = 0; s < SCENES; s++) printf("%s%llu", s ? "," : "", kern[s]);
    printf("],\"reused_by_scene\":[");
    for (unsigned s = 0; s < SCENES; s++) printf("%s%llu", s ? "," : "", reused[s]);
    printf("],\"evicted_by_scene\":[");
    for (unsigned s = 0; s < SCENES; s++) printf("%s%llu", s ? "," : "", evicted[s]);
    printf("]}\n");
    return 0;
}

// #970: the classes of the kernel allocations. Each step makes its textures, holds them all, reads the counters and
// lets them go (to the park, when they are parkable).
enum { STEPS = 10, MANY = NVMTL_TEX_PARK_N + 4 };
static void (*kclass_take)(uint64_t[NVMTL_KC_N + 2]);
static id<MTLTexture> plain(MTLPixelFormat f, NSUInteger w, NSUInteger h, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = usage;
    return [dev newTextureWithDescriptor:d];
}
static int classes(void) {
    static uint64_t kc[STEPS][NVMTL_KC_N + 2], kern[STEPS], reused[STEPS];
    uint64_t km[4], pc0[8], pc1[8];
    uint64_t x_alloc = 0, y_alloc = 0, z_alloc = 0, m_alloc = 0, plain_alloc = 0, depth_alloc = 0, own_alloc = 0, evicted_many = 0;
    kmem_take(km); kclass_take(kc[0]);
    for (unsigned s = 0; s < STEPS; s++) {
        @autoreleasepool {
            NSMutableArray *live = [NSMutableArray array];
            // 0: five targets of one bucket, three of a second, one of a third. 1: as many of other keys. 2: seven of the first.
            const unsigned nx = s == 0 ? 5 : s == 1 ? 5 : s == 2 ? 7 : 0, ny = s < 2 ? 3 : 0, nz = s < 2 ? 1 : 0;
            for (unsigned k = 0; k < nx; k++) { id<MTLTexture> t = target(W[0] + 5 * s + k, H[0]); CHECK(t != nil); if (!t) continue;
                [live addObject:t]; if (!x_alloc) x_alloc = nvi(t)->alloc; CHECK(nvi(t)->alloc == x_alloc); }
            for (unsigned k = 0; k < ny; k++) { id<MTLTexture> t = target(W[1] + 3 * s + k, H[1]); CHECK(t != nil); if (!t) continue;
                [live addObject:t]; if (!y_alloc) y_alloc = nvi(t)->alloc; CHECK(nvi(t)->alloc == y_alloc); }
            for (unsigned k = 0; k < nz; k++) { id<MTLTexture> t = target(W[2] + s, H[2]); CHECK(t != nil); if (!t) continue;
                [live addObject:t]; if (!z_alloc) z_alloc = nvi(t)->alloc; CHECK(nvi(t)->alloc == z_alloc); }
            if (s == 3) {   // a depth texture and a texture that is no render target
                id<MTLTexture> d = plain(MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
                id<MTLTexture> p = plain(MTLPixelFormatBGRA8Unorm, 512, 512, MTLTextureUsageShaderRead);
                CHECK(d != nil && p != nil);
                if (d) { [live addObject:d]; depth_alloc = nvi(d)->alloc; }
                if (p) { [live addObject:p]; plain_alloc = nvi(p)->alloc; }
            }
            if (s == 4 || s == 5 || s == 6) {   // a render target above 64 MB: its key, its key again, another key of its size
                id<MTLTexture> t = s == 6 ? target(4100, 4096) : target(4096, 4100);
                CHECK(t != nil);
                if (t) { [live addObject:t]; if (!own_alloc) own_alloc = nvi(t)->alloc; CHECK(nvi(t)->alloc == own_alloc); }
            }
            if (s >= 7) {   // more targets of one key than the park has entries, three times; the last with two more
                park_counts(pc0);
                for (unsigned k = 0; k < MANY + (s == 9 ? 2u : 0u); k++) { id<MTLTexture> t = target(64, 64); CHECK(t != nil); if (!t) break;
                    [live addObject:t]; if (!m_alloc) m_alloc = nvi(t)->alloc; }
            }
            kmem_take(km); kclass_take(kc[s]);
            kern[s] = km[0]; reused[s] = km[3];
            [live removeAllObjects];
        }
        if (s == 7) { park_counts(pc1); evicted_many = pc1[2] - pc0[2]; }
        uint64_t sum = 0;
        for (unsigned k = 0; k < NVMTL_KC_N; k++) sum += kc[s][k];
        CHECK(sum == kern[s]);   // every allocation has one class
    }
#define KC(s, first, growth, again, depth, unparked, own) \
    (kc[s][NVMTL_KC_FIRST] == (first) && kc[s][NVMTL_KC_GROWTH] == (growth) && kc[s][NVMTL_KC_AGAIN] == (again) && \
     kc[s][NVMTL_KC_DEPTH] == (depth) && kc[s][NVMTL_KC_UNPARKED] == (unparked) && kc[s][NVMTL_KC_OWN] == (own))
#define BIG(s, bytes, cls) (kc[s][NVMTL_KC_N] == (bytes) && kc[s][NVMTL_KC_N + 1] == (uint64_t)(cls))
    CHECK(x_alloc && y_alloc && z_alloc && m_alloc && x_alloc < y_alloc && y_alloc < z_alloc && m_alloc < x_alloc);   // four buckets
    CHECK(KC(0, 3, 6, 0, 0, 0, 0) && BIG(0, z_alloc, NVMTL_KC_FIRST));    // three buckets' first memory, six more live at once
    CHECK(kern[1] == 0 && reused[1] == 9 && KC(1, 0, 0, 0, 0, 0, 0) && BIG(1, 0, 0));   // other keys: the parked ones' memory
    CHECK(reused[2] == 5 && KC(2, 0, 2, 0, 0, 0, 0) && BIG(2, x_alloc, NVMTL_KC_GROWTH));   // seven live in a bucket that has five
    CHECK(KC(3, 0, 0, 0, 1, 1, 0) && plain_alloc > depth_alloc && BIG(3, plain_alloc, NVMTL_KC_UNPARKED));
    CHECK(own_alloc > (64ull << 20) && KC(4, 0, 0, 0, 0, 0, 1) && BIG(4, own_alloc, NVMTL_KC_OWN));
    CHECK(kern[5] == 0 && reused[5] == 0);                                 // its own key takes it from the park
    CHECK(reused[6] == 0 && KC(6, 0, 0, 0, 0, 0, 1));                      // another key of the same size does not
    CHECK(KC(7, 1, MANY - 1, 0, 0, 0, 0) && BIG(7, m_alloc, NVMTL_KC_GROWTH));
    CHECK(evicted_many >= 4);                                              // the park keeps NVMTL_TEX_PARK_N and drops the rest
    CHECK(KC(8, 0, 4 - kc[8][NVMTL_KC_AGAIN], kc[8][NVMTL_KC_AGAIN], 0, 0, 0));   // four misses after eviction
    CHECK(KC(9, 0, 6 - kc[9][NVMTL_KC_AGAIN], kc[9][NVMTL_KC_AGAIN], 0, 0, 0));   // then six, including two extra textures
    CHECK(kc[8][NVMTL_KC_N] == m_alloc && kc[9][NVMTL_KC_N] == m_alloc);
    printf("{\"case\":\"classes\",\"evicted_many\":%llu,\"steps\":[", (unsigned long long)evicted_many);
    for (unsigned s = 0; s < STEPS; s++) {
        printf("%s{\"kernel\":%llu,\"reused\":%llu,\"classes\":[", s ? "," : "", (unsigned long long)kern[s], (unsigned long long)reused[s]);
        for (unsigned k = 0; k < NVMTL_KC_N; k++) printf("%s%llu", k ? "," : "", (unsigned long long)kc[s][k]);
        printf("],\"largest\":%llu,\"largest_class\":%llu}", (unsigned long long)kc[s][NVMTL_KC_N], (unsigned long long)kc[s][NVMTL_KC_N + 1]);
    }
    printf("]}\n");
    return 0;
}

// #978: the park's age by process kind, its byte cap in the compositor, and memory pressure.
static void (*park_held)(uint64_t[2]);
static void (*park_pressure)(int);
static void (*park_pressure_counts)(uint64_t[2]);
static size_t (*allocated_bytes)(void);
enum { BIG_W = 3840, BIG_H = 2160, BIG_MAX = 64 };
static const uint64_t CAP = 1024ull << 20;   // NVMTL_TPARK_BYTES_BUCKET

static int age(int compositor) {
    uint64_t km[4], kc[NVMTL_KC_N + 2], pc0[8], pc1[8], ph[2];
    park_counts(pc0);
    const size_t baseline = allocated_bytes();
    @autoreleasepool { id<MTLTexture> t[3]; for (unsigned k = 0; k < 3; k++) { t[k] = target(W[0], H[0]); CHECK(t[k] != nil); } }
    park_held(ph);
    CHECK(ph[0] == 3);                        // three parked
    usleep(900000);                           // older than NVMTL_TEX_PARK_AGE_MS=500
    kmem_take(km); kclass_take(kc);
    unsigned long long big_alloc = 0, kept = 0, evicted = 0, big_kernel = 0, big_hit = 0, held_bytes = 0;
    @autoreleasepool {
        id<MTLTexture> t = target(W[0], H[0]);
        CHECK(t != nil);
        kmem_take(km); kclass_take(kc); park_counts(pc1); park_held(ph);
        if (compositor) {
            CHECK(pc1[3] == pc0[3]);                          // nothing expired
            CHECK(km[0] == 0 && pc1[1] == pc0[1] + 1);        // the texture is a parked one
            CHECK(ph[0] == 2);
        } else {
            CHECK(pc1[3] == pc0[3] + 3);                      // all three expired
            CHECK(km[0] == 1 && pc1[1] == pc0[1]);            // the texture's memory is the kernel's ...
            // The new allocation can arrive before or after the expired bucket memory reaches the kernel.
            CHECK(kc[NVMTL_KC_AGAIN] + kc[NVMTL_KC_GROWTH] == 1);
            CHECK(ph[0] == 0);
            park_pressure(1);
            CHECK(t != nil && allocated_bytes() == baseline + nvi(t)->alloc);   // the three retired allocations are gone
        }
    }
    if (compositor) {
        // The cap with entries that never age out: more 4K targets than 1 GB holds, live at once, then parked in order.
        park_counts(pc0);
        @autoreleasepool {
            id<MTLTexture> big[BIG_MAX]; unsigned n = 0;
            big[n] = target(BIG_W, BIG_H); CHECK(big[n] != nil);
            big_alloc = big[n] ? nvi(big[n])->alloc : 0; n++;
            CHECK(big_alloc >= (16ull << 20));
            kept = big_alloc ? CAP / big_alloc : 0;
            const unsigned want = (unsigned)kept + 3;
            CHECK(want <= BIG_MAX);
            for (; n < want && n < BIG_MAX; n++) { big[n] = target(BIG_W, BIG_H); CHECK(big[n] != nil); }
            kmem_take(km); big_kernel = km[0];
            for (unsigned k = 0; k < n; k++) big[k] = nil;
        }
        usleep(900000);
        park_counts(pc1); park_held(ph);
        evicted = pc1[2] - pc0[2]; held_bytes = ph[1];
        CHECK(big_kernel == kept + 3);                        // none of them was parked before
        CHECK(ph[1] <= CAP && ph[0] == kept && ph[1] == kept * big_alloc);   // the park is under its cap: only 4K targets left
        CHECK(evicted == 3 + 3);                              // the three older small targets, then the three oldest 4K ones
        CHECK(pc1[3] == pc0[3]);                              // and still nothing expired
        @autoreleasepool {
            id<MTLTexture> t = target(BIG_W, BIG_H);
            CHECK(t != nil);
            kmem_take(km); park_counts(pc0);
            big_hit = pc0[1] - pc1[1];
            CHECK(km[0] == 0 && big_hit == 1);                // 0.9 s later a parked one is served
        }
        park_pressure(1);
        CHECK(allocated_bytes() == baseline);   // pressure releases both reusable and retired allocations
    }
    printf("{\"case\":\"%s\",\"big_alloc\":%llu,\"kept\":%llu,\"evicted\":%llu,\"big_kernel\":%llu,\"held_bytes\":%llu,\"big_hit\":%llu}\n",
           compositor ? "keep" : "age", big_alloc, kept, evicted, big_kernel, held_bytes, big_hit);
    return 0;
}

// A unified compositor first takes its own bucket, then borrows the next size and accounts its whole BO.
static void borrow(void)
{
    uint64_t km[4], ph[2];
    const uint64_t mib = 1ull << 20;
    const size_t baseline = allocated_bytes();
    @autoreleasepool {
        NSMutableArray *live = [NSMutableArray array];
        id<MTLTexture> exact = target(1200, 1100);
        id<MTLTexture> donor = target(1400, 1300);
        id<MTLTexture> too_large = target(1800, 1300);
        if (!exact || !donor || !too_large) { CHECK(0); return; }
        CHECK(nvi(exact)->alloc == 6 * mib && nvi(donor)->alloc == 8 * mib && nvi(too_large)->alloc == 10 * mib);
        exact = nil;
        donor = nil;
        too_large = nil;
        park_held(ph);
        CHECK(ph[0] == 3 && ph[1] == 24 * mib);
        kmem_take(km);

        id<MTLTexture> a = target(1204, 1100);
        if (!a) { CHECK(0); return; }
        [live addObject:a];
        CHECK(nvi(a)->alloc == 6 * mib);
        id<MTLTexture> b = target(1208, 1100);
        if (!b) { CHECK(0); return; }
        [live addObject:b];
        CHECK(nvi(b)->alloc == 8 * mib && nvi(b)->park_dirty);
        kmem_take(km);
        CHECK(km[0] == 0 && km[3] == 2);
        park_held(ph);
        CHECK(ph[0] == 1 && ph[1] == 10 * mib);
        CHECK(allocated_bytes() == baseline + 24 * mib);

        id<MTLTexture> c = target(1212, 1100);
        if (!c) { CHECK(0); return; }
        CHECK(nvi(c)->alloc == 6 * mib);
        kmem_take(km);
        CHECK(km[0] == 1 && km[3] == 0);
        [live removeAllObjects];
    }
    park_held(ph);
    CHECK(ph[0] == 4 && ph[1] == 30 * mib);
    park_pressure(1);
    CHECK(allocated_bytes() == baseline);
}

static void (*park_spares)(uint64_t[2]);

static void reserve(void)
{
    uint64_t spares[2], km[4], ph[2];
    const uint64_t bytes = 6ull << 20;
    const size_t baseline = allocated_bytes();
    @autoreleasepool {
        id<MTLTexture> original = target(1200, 1100);
        if (!original) { CHECK(0); return; }
        CHECK(nvi(original)->alloc == bytes);
        original = nil;
    }
    park_spares(spares);
    CHECK(spares[0] == 0);
    @autoreleasepool {
        id<MTLTexture> first = target(1200, 1100);
        CHECK(first != nil);
        park_spares(spares);
        CHECK(spares[0] == 0);   // one observed reuse does not allocate a reserve
        first = nil;
    }
    @autoreleasepool {
        id<MTLTexture> live = target(1200, 1100);
        if (!live) { CHECK(0); return; }
        for (unsigned k = 0; k < 200; k++) {
            park_spares(spares);
            if (spares[0]) break;
            usleep(10000);
        }
        CHECK(spares[0] == 1 && spares[1] == 0);
        park_held(ph);
        CHECK(ph[0] == 1 && ph[1] == bytes);
        CHECK(allocated_bytes() == baseline + 2 * bytes);
        kmem_take(km);
        id<MTLTexture> taken = target(1204, 1100);
        if (!taken) { CHECK(0); return; }
        park_spares(spares);
        CHECK(spares[1] == 1 && nvi(taken)->alloc == bytes && nvi(taken)->park_dirty);
        kmem_take(km);
        CHECK(km[0] == 0 && km[3] == 1);
        park_pressure(1);       // reclaim a refilled spare or cancel the pending refill
        park_held(ph);
        CHECK(ph[0] == 0 && allocated_bytes() == baseline + 2 * bytes);
        CHECK(nvi(live)->alloc == bytes && nvi(taken)->alloc == bytes);   // both live during pressure reclaim
    }
    park_pressure(1);
    CHECK(allocated_bytes() == baseline);
}

// #880: recurring cold misses in the same 12 MiB, memory-type-0 bucket, with no parked donor.
static void cold_growth(void)
{
    uint64_t spares[2], held[2], km[4], classes[NVMTL_KC_N + 2];
    const uint64_t bytes = 12ull << 20;
    const size_t baseline = allocated_bytes();
    @autoreleasepool {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:1312 height:1920 mipmapped:NO];
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        CHECK([dev heapTextureSizeAndAlignWithDescriptor:d].size == 10813440);
        id<MTLTexture> first = [dev newTextureWithDescriptor:d];
        if (!first) { CHECK(0); return; }
        // mtype1 2: memory type 1, ANV's Xe2 compressed type, which a Private render target asks for (#716)
        CHECK(nvi(first)->alloc == bytes && nvi(first)->mtype1 == 2);
        usleep(50000);
        park_spares(spares);
        CHECK(spares[0] == 0 && spares[1] == 0);
        // The second cold allocation in the same burst creates no spare either.
        id<MTLTexture> second = [dev newTextureWithDescriptor:d];
        if (!second) { CHECK(0); return; }
        CHECK(nvi(second)->alloc == bytes && nvi(second)->mtype1 == 2);
        kclass_take(classes);
        CHECK(classes[NVMTL_KC_FIRST] == 1 && classes[NVMTL_KC_GROWTH] == 1);
        usleep(1100000);
        park_spares(spares);
        CHECK(spares[0] == 0 && spares[1] == 0);
        // A later burst with the same size still misses. It now schedules one spare.
        id<MTLTexture> recurring = [dev newTextureWithDescriptor:d];
        if (!recurring) { CHECK(0); return; }
        kclass_take(classes);
        CHECK(classes[NVMTL_KC_GROWTH] == 1);
        for (unsigned k = 0; k < 200; ++k) {
            park_spares(spares);
            if (spares[0]) break;
            usleep(10000);
        }
        park_held(held);
        CHECK(spares[0] == 1 && spares[1] == 0 && held[0] == 1 && held[1] == bytes);
        CHECK(allocated_bytes() == baseline + 4 * bytes);
        kmem_take(km);
        id<MTLTexture> third = [dev newTextureWithDescriptor:d];
        if (!third) { CHECK(0); return; }
        park_spares(spares);
        kmem_take(km);
        CHECK(spares[1] == 1 && km[0] == 0 && km[3] == 1 && nvi(third)->park_dirty);
        park_pressure(1);
        park_held(held);
        CHECK(held[0] == 0 && allocated_bytes() == baseline + 4 * bytes);
        CHECK(nvi(first)->mem && nvi(second)->mem && nvi(recurring)->mem && nvi(third)->mem);
    }
    park_pressure(1);
    CHECK(allocated_bytes() == baseline);
}

enum { SMALL = 100, BIG = 20 };
static int pressure(void) {
    uint64_t km[4], kc[NVMTL_KC_N + 2], pc0[8], pc1[8], ph[2], pp[2];
    unsigned long long big_alloc = 0, small_bytes = 0, removed = 0, freed = 0, held_after = 0, r = 0;
    park_pressure_counts(pp);
    CHECK(pp[0] == 0 && pp[1] == 0);
    @autoreleasepool {
        id<MTLTexture> small[SMALL], big[BIG];
        for (unsigned k = 0; k < SMALL; k++) { small[k] = target(64 + 4 * k, 64); CHECK(small[k] != nil); if (small[k]) small_bytes += nvi(small[k])->alloc; }
        for (unsigned k = 0; k < BIG; k++) { big[k] = target(BIG_W - 4 * k, BIG_H); CHECK(big[k] != nil);   // one bucket, 20 keys
            if (big[k]) { if (!big_alloc) big_alloc = nvi(big[k])->alloc; CHECK(nvi(big[k])->alloc == big_alloc); } }
        for (unsigned k = 0; k < SMALL; k++) small[k] = nil;   // parked oldest first: the small ones, then the 4K ones in order
        for (unsigned k = 0; k < BIG; k++) big[k] = nil;
    }
    park_held(ph); park_counts(pc0);
    CHECK(ph[0] == SMALL + BIG && ph[1] == small_bytes + BIG * big_alloc);
    CHECK(BIG * big_alloc > CAP / 2 && BIG * big_alloc <= CAP);   // more than a warning leaves, under the cap
    r = big_alloc ? BIG - (CAP / 2) / big_alloc : 0;              // 4K targets a warning takes after the small ones
    size_t a0 = allocated_bytes();
    park_pressure(0);
    park_held(ph); park_counts(pc1); park_pressure_counts(pp);
    removed = pp[0]; freed = a0 - allocated_bytes(); held_after = ph[1];
    CHECK(ph[1] <= CAP / 2);                                      // at most half the cap is left
    CHECK(pp[0] == SMALL + r && pp[1] == 1);                      // every older small one and the r oldest 4K ones
    CHECK(ph[0] == BIG - r && ph[1] == (BIG - r) * big_alloc);
    CHECK(freed == small_bytes + r * big_alloc);                  // their memory went back
    CHECK(pc1[2] == pc0[2] && pc1[3] == pc0[3] && pc1[4] == pc0[4]);   // not counted as evicted, expired or drained
    kmem_take(km); kclass_take(kc);
    @autoreleasepool {
        id<MTLTexture> a = r < BIG ? target(BIG_W - 4 * (NSUInteger)r, BIG_H) : nil;   // the oldest 4K target left: its key hits
        park_counts(pc0);
        CHECK(a != nil && pc0[1] == pc1[1] + 1);
        id<MTLTexture> b = r ? target(BIG_W - 4 * (NSUInteger)(r - 1), BIG_H) : nil;   // the newest one taken: its key misses
        park_counts(pc1); kmem_take(km); kclass_take(kc);
        CHECK(b != nil && pc1[1] == pc0[1] && km[0] == 0 && km[3] == 1);                // (its bucket still has memory)
        id<MTLTexture> c = target(64 + 4 * (SMALL - 1), 64);                            // the newest small one: gone as well
        park_counts(pc0); kmem_take(km); kclass_take(kc);
        CHECK(c != nil && pc0[1] == pc1[1] && km[0] == 1 && kc[NVMTL_KC_AGAIN] == 1);   // from the kernel, as class again
    }
    park_held(ph);
    CHECK(ph[0] == BIG - r + 1);                                  // a, b and c are parked again
    a0 = allocated_bytes();
    const uint64_t parked_bytes = ph[1];
    park_pressure(1);
    park_held(ph); park_pressure_counts(pp);
    CHECK(ph[0] == 0 && ph[1] == 0);                              // critical: nothing left
    CHECK(pp[0] == SMALL + r + (BIG - r + 1) && pp[1] == 2);
    CHECK(a0 - allocated_bytes() == parked_bytes);
    park_pressure(1);                                             // an empty park: nothing to do
    park_pressure_counts(pp);
    CHECK(pp[0] == SMALL + BIG + 1 && pp[1] == 3);
    park_counts(pc0); kmem_take(km);
    @autoreleasepool { id<MTLTexture> t = target(W[1], H[1]); CHECK(t != nil); }
    @autoreleasepool {
        id<MTLTexture> t = target(W[1], H[1]);
        park_counts(pc1); kmem_take(km);
        CHECK(t != nil && km[0] == 1 && pc1[0] == pc0[0] + 1 && pc1[1] == pc0[1] + 1);   // parked and served afterwards
    }
    printf("{\"case\":\"pressure\",\"big_alloc\":%llu,\"small_bytes\":%llu,\"warning_removed\":%llu,\"warning_freed\":%llu,"
           "\"held_after_warning\":%llu,\"removed_all\":%llu,\"events\":%llu}\n", big_alloc, small_bytes, removed, freed, held_after,
           (unsigned long long)pp[0], (unsigned long long)pp[1]);
    return 0;
}

static void (*census)(uint64_t *, uint64_t *, uint64_t *, uint64_t *, size_t *);
enum { SAME_FRAMES = 20 };
static int same(void) {
    uint64_t km[4], pc0[8], pc1[8], im, ig;
    unsigned hits_same_image = 0, live_one = 0;
    unsigned long long kern_after = 0, made_after = 0, im0 = 0;
    void *parked_img = NULL, *parked_mem = NULL;
    kmem_take(km);
    for (unsigned f = 0; f < SAME_FRAMES; f++) {
        park_counts(pc0);
        census(NULL, NULL, &im, NULL, NULL);
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLTexture> t = target(1000, 800);
            CHECK(t != nil);
            if (!t) break;
            if (f && nvi(t)->img == parked_img && nvi(t)->mem == parked_mem) hits_same_image++;
            parked_img = nvi(t)->img; parked_mem = nvi(t)->mem;
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted);
        }
        kmem_take(km);
        park_counts(pc1);
        uint64_t im1; census(NULL, NULL, &im1, &ig, NULL);
        if (f == 0) im0 = im1 - im;
        else { kern_after += km[0]; made_after += im1 - im; }
        if (im1 - ig == 1) live_one++;   // the one parked image, nothing else live between frames
        if (f) CHECK(pc1[1] == pc0[1] + 1);   // each later frame's target is a park hit of its own key
    }
    CHECK(im0 == 1);                          // the first frame makes the one image
    CHECK(made_after == 0);                   // a park hit makes no second image
    CHECK(kern_after == 0);                   // and takes no memory from the kernel
    CHECK(hits_same_image == SAME_FRAMES - 1);
    CHECK(live_one == SAME_FRAMES);
    printf("{\"case\":\"same\",\"made_first\":%llu,\"made_after\":%llu,\"kernel_after\":%llu,\"same_image\":%u,\"live_one\":%u}\n",
           im0, made_after, kern_after, hits_same_image, live_one);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: TexBucketTests <BigSurfMTLDriver> on|off|cycle|scenes|classes|age|keep|pressure|borrow|reserve|cold-growth|same\n"); return 2; }
    if (!strcmp(argv[2], "keep") || !strcmp(argv[2], "borrow") || !strcmp(argv[2], "reserve") || !strcmp(argv[2], "cold-growth") || !strcmp(argv[2], "same")) setprogname("WindowServer");   // #978: the compositor, named before the bundle reads it
    @autoreleasepool {
        if (!dlopen(argv[1], RTLD_NOW)) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        kmem_take = dlsym(RTLD_DEFAULT, "nvmtl_vk_kmem_take");
        park_counts = dlsym(RTLD_DEFAULT, "nvmtl_vk_tex_park_counts");
        if (!kmem_take || !park_counts) { fprintf(stderr, "no nvmtl_vk_kmem_take / nvmtl_vk_tex_park_counts\n"); return 3; }
        kclass_take = dlsym(RTLD_DEFAULT, "nvmtl_vk_kmem_class_take");
        park_held = dlsym(RTLD_DEFAULT, "nvmtl_vk_tex_park_held");
        park_pressure = dlsym(RTLD_DEFAULT, "nvmtl_vk_tex_park_pressure");
        park_pressure_counts = dlsym(RTLD_DEFAULT, "nvmtl_vk_tex_park_pressure_counts");
        allocated_bytes = dlsym(RTLD_DEFAULT, "nvmtl_vk_allocated_bytes");
        park_spares = dlsym(RTLD_DEFAULT, "nvmtl_vk_tex_park_spares");
        census = dlsym(RTLD_DEFAULT, "nvmtl_vk_counts");
        const int p978 = kclass_take && park_held && park_pressure && park_pressure_counts && allocated_bytes;
        Class D = NSClassFromString(@"BigSurfMTLDevice");
        if (!D) { fprintf(stderr, "no BigSurfMTLDevice\n"); return 3; }
        dev = class_createInstance(D, 0);   // never initialised: no accelerator port
        queue = [dev newCommandQueue];
        if (!queue) { fprintf(stderr, "no queue (Vulkan backend down?)\n"); return 3; }
        if (!strcmp(argv[2], "on")) run(1);
        else if (!strcmp(argv[2], "off")) run(0);
        else if (!strcmp(argv[2], "cycle")) cycle();
        else if (!strcmp(argv[2], "scenes")) scenes();
        else if (!strcmp(argv[2], "same")) { if (!census) { fprintf(stderr, "no nvmtl_vk_counts\n"); return 3; } same(); }
        else if (!strcmp(argv[2], "classes")) { if (!kclass_take) { fprintf(stderr, "no nvmtl_vk_kmem_class_take\n"); return 3; } classes(); }
        else if (!strcmp(argv[2], "age") || !strcmp(argv[2], "keep") || !strcmp(argv[2], "pressure") || !strcmp(argv[2], "borrow") || !strcmp(argv[2], "reserve") || !strcmp(argv[2], "cold-growth")) {
            if (!p978) { fprintf(stderr, "no nvmtl_vk_tex_park_pressure / _held / nvmtl_vk_kmem_class_take\n"); return 3; }
            if (!strcmp(argv[2], "pressure")) pressure();
            else if (!strcmp(argv[2], "borrow")) borrow();
            else if (!strcmp(argv[2], "reserve")) { if (!park_spares) return 3; reserve(); }
            else if (!strcmp(argv[2], "cold-growth")) { if (!park_spares) return 3; cold_growth(); }
            else age(!strcmp(argv[2], "keep"));
        }
        else { fprintf(stderr, "unknown case %s\n", argv[2]); return 2; }
    }
    fprintf(stderr, "%s: %s\n", argv[2], failures ? "FAILED" : "ok");
    fflush(stdout); fflush(stderr);
    _exit(failures ? 1 : 0);   // the uninitialised device must not reach its dealloc
}
