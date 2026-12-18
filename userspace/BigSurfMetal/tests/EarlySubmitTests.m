// #123 early submit (PLAN-early-submit section 6 item 6): the plugin's Objective-C command buffer, run on the Mac.
// The bundle is loaded as drawbench loads it, over the xe noop shim; the device is an uninitialised BigSurfMTLDevice
// instance (no accelerator port): queue, command buffer, textures and IOSurface textures need only the Vulkan
// backend. Private state is read through the runtime's ivar offsets.
//
// Build:
//   xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/EarlySubmitTests.m -o EarlySubmitTests \
//     -framework Foundation -framework Metal -framework IOSurface
// Run, one process per case (the switches are read once per process):
//   ENV="MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1"
//   env $ENV NVMTL_G79_OFF=ev ./EarlySubmitTests <bundle>/Contents/MacOS/BigSurfMTLDriver events
//   env $ENV NVMTL_EARLY=2 ./EarlySubmitTests <bundle>/Contents/MacOS/BigSurfMTLDriver split
//   env $ENV NVMTL_EARLY=3 NVMTL_LOG_PATH=<dir>/nvmtl.log ./EarlySubmitTests <bundle>/Contents/MacOS/BigSurfMTLDriver early
//   env $ENV ./EarlySubmitTests <bundle>/Contents/MacOS/BigSurfMTLDriver memory; env $ENV NVMTL_UNIFIED=0 ./EarlySubmitTests ... memory
//   env $ENV NVMTL_OPT=0x10 ./EarlySubmitTests <bundle>/Contents/MacOS/BigSurfMTLDriver pipes; env $ENV NVMTL_OPT=0x10 NVMTL_EARLY=3 ./EarlySubmitTests ... pipes
//   (the setRenderPipelineState skip is bigsurf-metal-opt bit 0x10, off by default)
//   env $ENV ./EarlySubmitTests <bundle>/Contents/MacOS/BigSurfMTLDriver depth
//   env $ENV ./EarlySubmitTests <bundle>/Contents/MacOS/BigSurfMTLDriver formats
//   env $ENV ./EarlySubmitTests <bundle>/Contents/MacOS/BigSurfMTLDriver glview
//   env $ENV ./EarlySubmitTests <bundle>/Contents/MacOS/BigSurfMTLDriver desckey
//   env $ENV ./EarlySubmitTests <bundle>/Contents/MacOS/BigSurfMTLDriver gldraw; env $ENV NVMTL_GL_NATIVE=0 ./EarlySubmitTests ... gldraw
// Exits 0 when every check of the case holds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include "../plugin/nvmtl_early.h"
#include "../plugin/nvmtl_vk.h"
#include "drawbench_spv.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;

// The ivar's address inside obj (the class's own layout, as the plugin compiled it).
static void *ivar(id obj, const char *name) {
    Ivar v = class_getInstanceVariable(object_getClass(obj), name);
    if (!v) { fprintf(stderr, "no ivar %s\n", name); _exit(3); }
    return (uint8_t *)(__bridge void *)obj + ivar_getOffset(v);
}
static id<MTLTexture> target(void) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    return [dev newTextureWithDescriptor:td];
}
// A clear-only render pass on t.
static void pass(id<MTLCommandBuffer> cb, id<MTLTexture> t) {
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
}
typedef struct { int scheduled, completed; MTLCommandBufferStatus statusAtScheduled; } handlers;
static void watch(id<MTLCommandBuffer> cb, handlers *h) {
    [cb addScheduledHandler:^(id<MTLCommandBuffer> b) { h->scheduled++; h->statusAtScheduled = b.status; }];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) { (void)b; h->completed++; }];
}
static unsigned parts_of(id<MTLCommandBuffer> cb) { return (unsigned)((__bridge NSArray *)*(void **)ivar(cb, "_parts")).count; }

// Event boundaries split a buffer into parts (NVMTL_G79_OFF=ev): status and handlers as for one part.
static void case_events(void) {
    id<MTLTexture> t = target();
    id<MTLEvent> ev = [dev newEvent];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    handlers h = { 0 }; watch(cb, &h);
    pass(cb, t); [cb encodeSignalEvent:ev value:1]; pass(cb, t); [cb encodeSignalEvent:ev value:2]; pass(cb, t);
    CHECK(parts_of(cb) == 2);
    CHECK(cb.status == MTLCommandBufferStatusNotEnqueued && h.scheduled == 0);
    [cb commit]; [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
    CHECK(h.scheduled == 1 && h.completed == 1 && h.statusAtScheduled >= MTLCommandBufferStatusScheduled);
    CHECK(cb.GPUStartTime <= cb.GPUEndTime);
    // a multi-part buffer released without commit: no handler runs, the queue goes on
    handlers g = { 0 };
    @autoreleasepool {
        id<MTLCommandBuffer> dropped = [queue commandBuffer]; watch(dropped, &g);
        pass(dropped, t); [dropped encodeSignalEvent:ev value:3]; pass(dropped, t);
        CHECK(parts_of(dropped) == 1);
    }
    id<MTLCommandBuffer> next = [queue commandBuffer];
    pass(next, t); [next commit]; [next waitUntilCompleted];
    CHECK(next.status == MTLCommandBufferStatusCompleted);
    CHECK(g.scheduled == 0 && g.completed == 0);
}

static IOSurfaceRef surface(void) {
    return IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @64,
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @(0x42475241) /* 'BGRA' */ });
}
static id<MTLTexture> surface_target(IOSurfaceRef s) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td iosurface:s plane:0];
}
static BOOL host_on(id<MTLTexture> t) { return *(BOOL *)ivar(t, "_hostOn"); }
#define EARLY(cb, f) (((nvmtl_early_rec *)ivar(cb, "_early"))->f)

// Mode 2 (NVMTL_EARLY=2): 61 passes seal after 16 and 40 ended passes; everything is submitted at commit. The
// surface written in every part is published once (its seed moves once), scheduled and completed are reported once.
static void case_split(void) {
    IOSurfaceRef s = surface();
    id<MTLTexture> st = surface_target(s), t = target();
    CHECK(st && host_on(st));   // the surface's own pages: admitted by E9
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    handlers h = { 0 }; watch(cb, &h);
    for (int k = 0; k < 61; k++) pass(cb, k % 3 ? t : st);
    CHECK(parts_of(cb) == 2 && EARLY(cb, points) == 2 && EARLY(cb, parts) == 2 && EARLY(cb, passes) == 40 && EARLY(cb, refused) == 0);
    CHECK(cb.status == MTLCommandBufferStatusNotEnqueued && h.scheduled == 0);
    const uint32_t seed = IOSurfaceGetSeed(s);
    [cb commit]; [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
    CHECK(h.scheduled == 1 && h.completed == 1);
    CHECK(IOSurfaceGetSeed(s) == seed + 1);
    // a buffer of 16 passes has no early point; a compute encoder ends early points for its buffer (E8)
    id<MTLCommandBuffer> small = [queue commandBuffer];
    for (int k = 0; k < 16; k++) pass(small, t);
    CHECK(parts_of(small) == 0 && EARLY(small, points) == 0);
    [small commit];
    id<MTLCommandBuffer> mixed = [queue commandBuffer];
    for (int k = 0; k < 10; k++) pass(mixed, t);
    [[mixed computeCommandEncoder] endEncoding];
    for (int k = 0; k < 20; k++) pass(mixed, t);
    CHECK(parts_of(mixed) == 0 && EARLY(mixed, computes) == 1 && EARLY(mixed, refused) > 0 && (EARLY(mixed, why) & 8));
    [mixed commit]; [mixed waitUntilCompleted];
    CHECK(mixed.status == MTLCommandBufferStatusCompleted);
    CFRelease(s);
}

static unsigned uint_ivar(id o, const char *name) { return *(unsigned *)ivar(o, name); }
static NSUInteger nsuint_ivar(id o, const char *name) { return *(NSUInteger *)ivar(o, name); }
static int log_has(const char *what) {
    const char *path = getenv("NVMTL_LOG_PATH");
    FILE *f = path ? fopen(path, "r") : NULL;
    if (!f) return 0;
    char line[4096]; int hit = 0;
    while (!hit && fgets(line, sizeof line, f)) hit = strstr(line, what) != NULL;
    fclose(f);
    return hit;
}

// Mode 3 (NVMTL_EARLY=3): parts go before commit, nothing else does.
static void case_early(void) {
    id<MTLTexture> t = target();
    MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; md.storageMode = MTLStorageModeManaged;
    id<MTLTexture> m = [dev newTextureWithDescriptor:md];
    id<MTLBuffer> vb = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    {   // 40 passes: one part after 16, submitted in order before commit; status and handlers wait for the commit
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        handlers h = { 0 }; watch(cb, &h);
        for (int k = 0; k < 40; k++) {
            if (k == 2) {   // a pass of the early part reads vb and writes m
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = m; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e setVertexBuffer:vb offset:0 atIndex:0]; [e endEncoding];
            } else pass(cb, t);
            if (k == 20) {   // CPU writes after the early part went: seen at commit, not by the part
                ((uint8_t *)vb.contents)[3] ^= 0x5a;
                uint32_t px[16] = { 0 }; [m replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:px bytesPerRow:16];
            }
        }
        CHECK(EARLY(cb, points) == 1 && EARLY(cb, parts) == 1 && uint_ivar(cb, "_earlySubmitted") == 1);
        CHECK(nsuint_ivar(cb, "_nextSubmit") == 1 && parts_of(cb) == 1);
        usleep(20000);
        CHECK(cb.status == MTLCommandBufferStatusNotEnqueued && h.scheduled == 0 && h.completed == 0);
        [cb commit]; [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
        CHECK(h.scheduled == 1 && h.completed == 1);
        CHECK(EARLY(cb, stale) >= 1 && EARLY(cb, late) >= 1 && EARLY(cb, sched_pre) == 0);
    }
    {   // #411 CoreAnimation's pool flush (MetalBufferPool::retire_active from MetalContext::flush, before commit):
        // the draws' vertex data is appended to one live pool buffer, then didModifyRange: covers all of it. The
        // early part's bytes were written before its pass: no late write, no stale probe. A texture upload into a
        // texture the part sampled is still late.
        id<MTLBuffer> pool = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int k = 0; k < 40; k++) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            memset((uint8_t *)pool.contents + k * 64, k + 1, 64);   // this pass's vertices, written before it is encoded
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setVertexBuffer:pool offset:(NSUInteger)k * 64 atIndex:0];
            if (k == 3) [e setFragmentTexture:m atIndex:0];
            [e endEncoding];
        }
        CHECK(EARLY(cb, points) == 1 && uint_ivar(cb, "_earlySubmitted") == 1);
        [pool didModifyRange:NSMakeRange(0, 40 * 64)];
        [cb commit]; [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
        CHECK(EARLY(cb, late) == 0 && EARLY(cb, stale) == 0);
        id<MTLCommandBuffer> up = [queue commandBuffer];
        for (int k = 0; k < 40; k++) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            id<MTLRenderCommandEncoder> e = [up renderCommandEncoderWithDescriptor:rp];
            if (k == 3) [e setFragmentTexture:m atIndex:0];
            [e endEncoding];
            if (k == 20) { uint32_t px[16] = { 0 }; [m replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:px bytesPerRow:16]; }
        }
        [up commit]; [up waitUntilCompleted];
        CHECK(up.status == MTLCommandBufferStatusCompleted && EARLY(up, late) == 1);
    }
    {   // E6: an enqueued, uncommitted buffer ahead on the queue holds early parts back until it is submitted
        id<MTLCommandBuffer> ahead = [queue commandBuffer]; [ahead enqueue];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int k = 0; k < 17; k++) pass(cb, t);
        CHECK(EARLY(cb, refused) == 1 && (EARLY(cb, why) & NVMTL_EARLY_E6_QUEUE) && uint_ivar(cb, "_earlySubmitted") == 0);
        pass(ahead, t); [ahead commit]; [ahead waitUntilCompleted];
        pass(cb, t);
        CHECK(uint_ivar(cb, "_earlySubmitted") == 1);
        [cb commit]; [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted);
    }
    {   // E9: a no-copy buffer that was copied (not imported) refuses for good
        void *raw = NULL; posix_memalign(&raw, 16384, 3 * 16384);
        id<MTLBuffer> nc = [dev newBufferWithBytesNoCopy:(uint8_t *)raw + 64 length:16384 options:MTLResourceStorageModeShared deallocator:nil];
        CHECK(nc && *(void **)ivar(nc, "_hostPtr"));
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e useResource:nc usage:MTLResourceUsageRead stages:MTLRenderStageVertex]; [e endEncoding];
        for (int k = 0; k < 30; k++) pass(cb, t);
        CHECK(EARLY(cb, points) == 0 && (EARLY(cb, why) & NVMTL_EARLY_E9_RESOURCE) && parts_of(cb) == 0);
        [cb commit]; [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted);
        nc = nil;
    }
    {   // a buffer committed inside another's window is counted; so is each resource of its part an early part holds
        id<MTLCommandBuffer> big = [queue commandBuffer];
        handlers h = { 0 }; watch(big, &h);
        for (int k = 0; k < 20; k++) pass(big, t);
        CHECK(uint_ivar(big, "_earlySubmitted") == 1);
        id<MTLCommandBuffer> inside = [queue commandBuffer];
        pass(inside, t); [inside commit]; [inside waitUntilCompleted];
        CHECK(inside.status == MTLCommandBufferStatusCompleted && EARLY(inside, overlap) == 1);
        CHECK(big.status == MTLCommandBufferStatusNotEnqueued && h.scheduled == 0);
        [big commit]; [big waitUntilCompleted];
        CHECK(big.status == MTLCommandBufferStatusCompleted && EARLY(big, conflicts) >= 1 && h.scheduled == 1);
    }
    {   // released without commit after an early submit: the part is finished, no handler runs, it is counted
        handlers g = { 0 };
        @autoreleasepool {
            id<MTLCommandBuffer> dropped = [queue commandBuffer]; watch(dropped, &g);
            for (int k = 0; k < 20; k++) pass(dropped, t);
            CHECK(uint_ivar(dropped, "_earlySubmitted") == 1);
        }
        id<MTLCommandBuffer> next = [queue commandBuffer];
        pass(next, t); [next commit]; [next waitUntilCompleted];
        CHECK(next.status == MTLCommandBufferStatusCompleted && EARLY(next, abandoned) == 1);
        usleep(20000);
        CHECK(g.scheduled == 0 && g.completed == 0);
        CHECK(!log_has("G-SUB BUG"));
    }
}

// #123 setRenderPipelineState: the state set again, or replaced before a draw, sends no Vulkan bind; each draw
// records with the encoder's state. Run with the defaults and with NVMTL_EARLY=3 (the 17th encoder's creation seals
// and submits a part, and the encoders after it record into a new Vulkan command buffer).
static void *g_bundle;
static void case_pipes(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(g_bundle, "nvmtl_vk_pipeline_create_rt");
    __typeof__(nvmtl_vk_op_counts) *op_counts = dlsym(g_bundle, "nvmtl_vk_op_counts");
    CHECK(create_rt && op_counts); if (!create_rt || !op_counts) return;
    id<MTLTexture> t = target();
    nvk_rt rt; memset(&rt, 0, sizeof rt);
    rt.ncol = 1; rt.cfmt[0] = ((nvk_image *)ivar(t, "_i"))->fmt;
    rt.blend[0] = (nvk_blend_state){ 1, 1, 7, 0, 1, 7, 0, 0xf };
    nvk_vertex_input vin; memset(&vin, 0, sizeof vin);
    vin.nattr = 1; vin.attr[0].location = 0; vin.attr[0].buffer = 1; vin.attr[0].mtlfmt = 31 /* MTLVertexFormatFloat4 */;
    vin.layout[1].stride = 16; vin.layout[1].step = 1; vin.layout[1].rate = 1;
    Class P = NSClassFromString(@"BigSurfMTLRenderPipelineState");
    id<MTLRenderPipelineState> a = [P new], b = [P new];
    nvk_pipeline *pa = ivar(a, "_p"), *pb = ivar(b, "_p");
    CHECK(!create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_a_frag, sizeof spv_db_a_frag, &rt, &vin, 1, NULL, pa) &&
          !create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_b_frag, sizeof spv_db_b_frag, &rt, &vin, 1, NULL, pb));
    id<MTLBuffer> vb = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    nvk_cmdbuf *c = ivar(cb, "_c");
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    uint64_t oc[NVMTL_OC_N]; op_counts(oc);
    for (int k = 0; k < 20; k++) {
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setVertexBuffer:vb offset:0 atIndex:1];
        [e setRenderPipelineState:a];                                 // begins the pass: bind 1 (A)
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        CHECK(c->dyn.pipe == pa->pipe);
        [e setRenderPipelineState:a];                                 // again: nothing
        [e setRenderPipelineState:b]; [e setRenderPipelineState:a];   // replaced before a draw: nothing
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        CHECK(c->dyn.pipe == pa->pipe);
        [e setRenderPipelineState:b];                                 // drawn: bind 2 (B)
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        CHECK(c->dyn.pipe == pb->pipe);
        [e setRenderPipelineState:a]; [e setRenderPipelineState:b];   // back to B before a draw: nothing
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e setRenderPipelineState:a];                                 // drawn: bind 3 (A)
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        CHECK(c->dyn.pipe == pa->pipe);
        [e endEncoding];
        op_counts(oc);
        if (oc[NVMTL_OC_PIPE_BIND] != 3) fprintf(stderr, "encoder %d: %llu pipeline binds\n", k, (unsigned long long)oc[NVMTL_OC_PIPE_BIND]);
        CHECK(oc[NVMTL_OC_PIPE_BIND] == 3);
    }
    const char *m = getenv("NVMTL_EARLY");
    CHECK(m && !strcmp(m, "3") ? parts_of(cb) == 1 : parts_of(cb) == 0);
    [cb commit]; [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
}

// #124: a Depth32Float texture a shader may sample (ShaderRead, or Unknown) ends its render pass in
// SHADER_READ_ONLY_OPTIMAL (5), where ANV has resolved the HiZ fast clear into the surface the sampler reads; a
// RenderTarget-only one stays in DEPTH_STENCIL_ATTACHMENT_OPTIMAL (3). Clear-only passes, as the gpubench shadow map's.
// #117 memory figures through the device (the noop shim's ANV is an integrated Lunar Lake: one heap). Unified (the
// default): no dedicated memory and a working set of the heap's measured budget, no card reserves; NVMTL_UNIFIED=0:
// the discrete figures (the heap as dedicated memory, the reserve formula).
static void case_memory(int unified) {
    void (*figures)(uint64_t *, uint64_t *, uint64_t *, int *, uint64_t *) = dlsym(g_bundle, "nvmtl_vk_mem_figures");
    CHECK(figures != NULL); if (!figures) return;
    uint64_t heap = 0, bud = 0, used = 0, wsd = 0; int ms = 0;
    const uint64_t ws = [dev recommendedMaxWorkingSetSize];
    const uint64_t ded = ((uint64_t (*)(id, SEL))(void *)objc_msgSend)(dev, sel_registerName("dedicatedMemorySize"));
    figures(&heap, &bud, &used, &ms, &wsd);
    CHECK(heap > 0 && [dev hasUnifiedMemory] == (unified != 0));
    if (unified) { CHECK(ded == 0); CHECK(ws == (ms && bud ? (bud < heap ? bud : heap) : heap / 10 * 7) || ws == (1ull << 30)); CHECK(ws >= wsd); }
    else { CHECK(ded == heap); CHECK(ws == wsd); }
    fprintf(stderr, "memory: heap %llu MB budget %llu MB (%d) ws %llu MB discrete %llu MB dedicated %llu MB\n",
            (unsigned long long)(heap >> 20), (unsigned long long)(bud >> 20), ms, (unsigned long long)(ws >> 20),
            (unsigned long long)(wsd >> 20), (unsigned long long)(ded >> 20));
}
static void case_depth(void) {
    const MTLTextureUsage usage[3] = { MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLTextureUsageRenderTarget,
                                       MTLTextureUsageUnknown };
    for (int k = 0; k < 3; k++) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        td.usage = usage[k]; td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> z = [dev newTextureWithDescriptor:td], t = target();
        CHECK(z && t);
        if (!z || !t) continue;
        const nvk_image *i = ivar(z, "_i");
        const uint32_t want = k == 1 ? 3u : 5u;
        CHECK(i->ds_sampled == (k != 1));
        CHECK(((i->usage & 4u) != 0) == (k != 1));   // VK_IMAGE_USAGE_SAMPLED_BIT only when a shader may read it
        for (int round = 0; round < 2; round++) {   // a Clear pass, then a Load pass
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.depthAttachment.texture = z; rp.depthAttachment.clearDepth = 1.0;
            rp.depthAttachment.loadAction = round ? MTLLoadActionLoad : MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionStore;
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
            if (i->layout != want) fprintf(stderr, "depth usage 0x%lx round %d: layout %u, want %u\n", (unsigned long)usage[k], round, i->layout, want);
            CHECK(i->layout == want);
        }
    }
}

// #128 X5/X6g: the display-surface formats of a 30-bit head ('l10r' as BGR10A2Unorm) and of EDR ('RGhA' as
// RGBA16Float), with 'R10k' (CAMetalLayer's RGB10A2Unorm) and 'BGRA' beside them, as CoreDisplay and CoreAnimation
// wrap them: IOSurface render targets over the surface's own pages, private and 4x textures of the same format, a
// blended pipeline, Clear passes with values above 1.0 for half float, a 4x resolve into the surface, a full blit that
// needs no copy-in, and what CoreAnimation asks of the device about BGR10A2 and the XR formats.
static void case_formats(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(g_bundle, "nvmtl_vk_pipeline_create_rt");
    CHECK(create_rt != NULL); if (!create_rt) return;
    static const struct { MTLPixelFormat f; uint32_t fcc, bpe, vk; } fm[] = {
        { MTLPixelFormatBGRA8Unorm, 0x42475241 /* 'BGRA' */, 4, 44 /* VK_FORMAT_B8G8R8A8_UNORM */ },
        { MTLPixelFormatBGR10A2Unorm, 0x6c313072 /* 'l10r' */, 4, 58 /* VK_FORMAT_A2R10G10B10_UNORM_PACK32 */ },
        { MTLPixelFormatRGB10A2Unorm, 0x5231306b /* 'R10k' */, 4, 64 /* VK_FORMAT_A2B10G10R10_UNORM_PACK32 */ },
        { MTLPixelFormatRGBA16Float, 0x52476841 /* 'RGhA' */, 8, 97 /* VK_FORMAT_R16G16B16A16_SFLOAT */ },
    };
    const uint32_t W = 256, H = 64;
    for (unsigned k = 0; k < sizeof fm / sizeof fm[0]; k++) {
        const size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, (size_t)W * fm[k].bpe);
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H),
            (id)kIOSurfaceBytesPerElement: @(fm[k].bpe), (id)kIOSurfaceBytesPerRow: @(row), (id)kIOSurfacePixelFormat: @(fm[k].fcc) });
        CHECK(s != NULL); if (!s) continue;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fm[k].f width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> st = [dev newTextureWithDescriptor:td iosurface:s plane:0];
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> pt = [dev newTextureWithDescriptor:td];
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fm[k].f width:W height:H mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4; md.usage = MTLTextureUsageRenderTarget; md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> mt = [dev newTextureWithDescriptor:md];
        if (!st || !pt || !mt) fprintf(stderr, "format %lu: surface %p private %p 4x %p\n", (unsigned long)fm[k].f, st, pt, mt);
        CHECK(st && pt && mt); if (!st || !pt || !mt) { CFRelease(s); continue; }
        const nvk_image *si = ivar(st, "_i"), *pi = ivar(pt, "_i"), *mi = ivar(mt, "_i");
        CHECK(si->fmt == fm[k].vk && pi->fmt == fm[k].vk && mi->fmt == fm[k].vk);
        CHECK(si->bpp == fm[k].bpe && pi->bpp == fm[k].bpe);
        CHECK(host_on(st));                                   // the GPU maps the surface's pages: no copy in or out
        CHECK((si->usage & 0x14u) == 0x14u);                  // COLOR_ATTACHMENT | SAMPLED on the linear alias
        CHECK((pi->usage & 0x14u) == 0x14u && mi->samples == 4);
        NSDictionary *props = ((NSDictionary *(*)(id, SEL, id))objc_msgSend)(dev, sel_registerName("copyIOSurfaceSharedTextureProperties:"), td);
        CHECK([props[(id)kIOSurfaceBytesPerElement] unsignedIntValue] == fm[k].bpe);
        // A source-over blended pipeline for the format.
        nvk_rt rt; memset(&rt, 0, sizeof rt);
        rt.ncol = 1; rt.cfmt[0] = fm[k].vk;
        rt.blend[0] = (nvk_blend_state){ 1, 6, 7, 0, 1, 7, 0, 0xf };
        nvk_vertex_input vin; memset(&vin, 0, sizeof vin);
        vin.nattr = 1; vin.attr[0].location = 0; vin.attr[0].buffer = 1; vin.attr[0].mtlfmt = 31 /* MTLVertexFormatFloat4 */;
        vin.layout[1].stride = 16; vin.layout[1].step = 1; vin.layout[1].rate = 1;
        id<MTLRenderPipelineState> ps = [NSClassFromString(@"BigSurfMTLRenderPipelineState") new];
        CHECK(!create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_a_frag, sizeof spv_db_a_frag, &rt, &vin, 1, NULL, ivar(ps, "_p")));
        id<MTLBuffer> vb = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        // Clear the private texture (half float: values above 1.0 and below 0), draw into the surface over a Clear.
        const BOOL half = fm[k].f == MTLPixelFormatRGBA16Float;
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = pt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = half ? MTLClearColorMake(4.0, 1.5, -0.25, 1.0) : MTLClearColorMake(1.0 / 1023, 512.0 / 1023, 1.0, 1.0);
        [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        rp.colorAttachments[0].texture = st;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setVertexBuffer:vb offset:0 atIndex:1]; [e setRenderPipelineState:ps];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        // A 4x pass resolved into the surface.
        rp.colorAttachments[0].texture = mt; rp.colorAttachments[0].resolveTexture = st;
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        // A full blit of the private texture over the surface defines all of it: no copy-in is recorded.
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromTexture:pt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                 toTexture:st destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
        NSSet *over = *(__unsafe_unretained NSMutableSet **)ivar(cb, "_surfOverwrites");
        CHECK([over containsObject:st]);
        [cb commit]; [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) fprintf(stderr, "format %lu: status %ld error %s\n", (unsigned long)fm[k].f,
            (long)cb.status, cb.error.description.UTF8String);
        CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
        CFRelease(s);
    }
    BOOL (*ask)(id, SEL) = (BOOL (*)(id, SEL))objc_msgSend;
    CHECK(ask(dev, sel_registerName("supportsBGR10A2")));
    CHECK(!ask(dev, sel_registerName("supportsExtendedXR10Formats")));
    for (NSUInteger f = 552; f <= 555; f++) {   // BGRA10_XR, BGRA10_XR_sRGB, BGR10_XR, BGR10_XR_sRGB: not made
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)f width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
        CHECK([dev newTextureWithDescriptor:td] == nil);
    }
}

// #952: an OpenGL window's frame. AppleMetalOpenGLRenderer draws it into the window's BGRA8Unorm_sRGB IOSurface texture
// through a BGRA8Unorm texture view, colour loaded, no depth. That pass begins and its buffer completes, on the surface
// texture and on a private texture of the same format.
static void case_glview(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(g_bundle, "nvmtl_vk_pipeline_create_rt");
    CHECK(create_rt != NULL); if (!create_rt) return;
    IOSurfaceRef s = surface();
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> st = [dev newTextureWithDescriptor:td iosurface:s plane:0];
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> pt = [dev newTextureWithDescriptor:td];
    CHECK(st && pt); if (!st || !pt) return;
    CHECK(host_on(st));
    nvk_rt rt; memset(&rt, 0, sizeof rt);
    rt.ncol = 1; rt.cfmt[0] = 44 /* VK_FORMAT_B8G8R8A8_UNORM */;
    rt.blend[0] = (nvk_blend_state){ 1, 1, 7, 0, 1, 7, 0, 0xf };
    nvk_vertex_input vin; memset(&vin, 0, sizeof vin);
    vin.nattr = 1; vin.attr[0].location = 0; vin.attr[0].buffer = 1; vin.attr[0].mtlfmt = 31 /* MTLVertexFormatFloat4 */;
    vin.layout[1].stride = 16; vin.layout[1].step = 1; vin.layout[1].rate = 1;
    id<MTLRenderPipelineState> a = [NSClassFromString(@"BigSurfMTLRenderPipelineState") new];
    CHECK(!create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_a_frag, sizeof spv_db_a_frag, &rt, &vin, 1, NULL, ivar(a, "_p")));
    id<MTLBuffer> vb = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    for (id<MTLTexture> t in @[ st, pt ]) {
        CHECK(((nvk_image *)ivar(t, "_i"))->fmt == 50 /* VK_FORMAT_B8G8R8A8_SRGB */);
        id<MTLTexture> view = [t newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
        CHECK(view != nil); if (!view) continue;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = view; rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        CHECK(e != nil); if (!e) continue;
        [e setVertexBuffer:vb offset:0 atIndex:1];
        [e setRenderPipelineState:a];
        CHECK(*(BOOL *)ivar(e, "_begun"));   // the pass began: the draw below is recorded
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
    }
    CFRelease(s);
}

// #971 GL2b: draws as AppleMetalOpenGLRenderer issues them once its capability word has bit 3 and the device answers
// supportsPrimitiveType: for fans, quads and quad strips. The renderer no longer rewrites indices, so the encoder gets
// the application's own index buffer, GL's provoking vertex convention through setProvokingVertexMode:, and Metal's
// private primitive types. The noop shim draws nothing: what is checked is what reaches Vulkan (the command buffer's
// last-sent state and the operation counters). The pictures are checked by GlNativeTests (the quad patterns) and by
// tools/glprobe on the Surface.
static void case_gldraw(BOOL on) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(g_bundle, "nvmtl_vk_pipeline_create_rt");
    __typeof__(nvmtl_vk_op_counts) *op_counts = dlsym(g_bundle, "nvmtl_vk_op_counts");
    __typeof__(nvmtl_vk_have_provoking_last) *have_last = dlsym(g_bundle, "nvmtl_vk_have_provoking_last");
    CHECK(create_rt && op_counts && have_last); if (!create_rt || !op_counts || !have_last) return;
    // What the renderer asks the device (GLDDeviceRec::initWithDisplayMask: types 5-9; 0-4 are its base mask).
    BOOL (*supports)(id, SEL, NSUInteger) = (BOOL (*)(id, SEL, NSUInteger))objc_msgSend;
    const SEL sp = sel_registerName("supportsPrimitiveType:");
    for (NSUInteger t = 0; t <= 9; t++)
        CHECK(supports(dev, sp, t) == (t <= 4 || (on && t >= 6 && t <= 8)));   // never line loops (5) or polygons (9)
    CHECK(have_last() == 1);   // ANV: VK_EXT_provoking_vertex and extendedDynamicState3ProvokingVertexMode
    id<MTLTexture> t = target();
    nvk_rt rt; memset(&rt, 0, sizeof rt);
    rt.ncol = 1; rt.cfmt[0] = 44 /* VK_FORMAT_B8G8R8A8_UNORM */;
    rt.blend[0] = (nvk_blend_state){ 1, 1, 7, 0, 1, 7, 0, 0xf };
    nvk_vertex_input vin; memset(&vin, 0, sizeof vin);
    vin.nattr = 1; vin.attr[0].location = 0; vin.attr[0].buffer = 1; vin.attr[0].mtlfmt = 31 /* MTLVertexFormatFloat4 */;
    vin.layout[1].stride = 16; vin.layout[1].step = 1; vin.layout[1].rate = 1;
    id<MTLRenderPipelineState> ps = [NSClassFromString(@"BigSurfMTLRenderPipelineState") new];
    CHECK(!create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_a_frag, sizeof spv_db_a_frag, &rt, &vin, 1, NULL, ivar(ps, "_p")));
    id<MTLBuffer> vb = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLBuffer> ib = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
    uint16_t *idx = ib.contents;
    static const uint16_t quad_src[8] = { 10, 11, 12, 13, 20, 21, 22, 23 };
    for (int i = 0; i < 8; i++) idx[i] = (uint16_t)i;        // the strip's indices, at offset 0
    memcpy(idx + 16, quad_src, sizeof quad_src);             // two quads' indices, at offset 32
    const void *appIB = ((nvk_buffer *)ivar(ib, "_b"))->buf;
    void (*provoke)(id, SEL, NSUInteger) = (void (*)(id, SEL, NSUInteger))objc_msgSend;
    const SEL pv = sel_registerName("setProvokingVertexMode:");

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    const nvk_cmdbuf *c = ivar(cb, "_c");
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    // nvmtl_vk_op_counts hands out the counts since its last call: n[] adds them up from here on.
    uint64_t n[NVMTL_OC_N] = { 0 }, d[NVMTL_OC_N];
    op_counts(d);
#define TAKE() do { op_counts(d); for (int i_ = 0; i_ < NVMTL_OC_N; i_++) n[i_] += d[i_]; } while (0)
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    CHECK(e != nil && [e respondsToSelector:pv]); if (!e || ![e respondsToSelector:pv]) return;
    [e setVertexBuffer:vb offset:0 atIndex:1];
    [e setRenderPipelineState:ps];
    CHECK(c->dyn.prov1 == 1);   // a pass starts with Metal's rule, the first vertex
    // 1. Flat shading under GL_FIRST_VERTEX_CONVENTION, glDrawElements(GL_TRIANGLE_STRIP): mode 0, then the draw with
    //    the application's index buffer as it is.
    provoke(e, pv, 0);
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:8 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0
               instanceCount:1 baseVertex:0 baseInstance:0];
    TAKE();
    CHECK(c->dyn.prov1 == 1 && c->dyn.topo1 == MTLPrimitiveTypeTriangleStrip + 1);
    CHECK(c->dyn.ib == appIB && c->dyn.ib_off == 0 && c->dyn.ib32_1 == 1);   // no rewrite: the caller's indices, 16-bit
    CHECK(n[NVMTL_OC_PROVOKE_FIRST] == 1 && n[NVMTL_OC_PROVOKE_LAST] == 0);   // sent once, at the pass begin
    CHECK(n[NVMTL_OC_QUAD_DRAW] == 0 && n[NVMTL_OC_QUAD_INDEXED] == 0);
    // 2. GL's default, GL_LAST_VERTEX_CONVENTION: mode 1 once, then draws; the same mode again sends nothing.
    provoke(e, pv, 1);
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0
               instanceCount:1 baseVertex:0 baseInstance:0];
    provoke(e, pv, 1);
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    TAKE();
    CHECK(c->dyn.prov1 == 2 && n[NVMTL_OC_PROVOKE_LAST] == 1);
    CHECK(c->dyn.ib == appIB);
    // 3. A fan the device draws itself: under the first convention the renderer sends mode 2 for it.
    provoke(e, pv, 2);
    [e drawPrimitives:(MTLPrimitiveType)6 vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:0];
    TAKE();
    if (on) CHECK(c->dyn.topo1 == 6 + 1 && c->dyn.prov1 == 1);
    else CHECK(c->dyn.topo1 == MTLPrimitiveTypeTriangle + 1);   // refused: not drawn
    // 4. glBegin(GL_QUADS) from a display list (Chess's pieces): no index buffer from the renderer. Two draws under
    //    the last-vertex convention bind one pattern buffer once; the first vertex is the base vertex.
    provoke(e, pv, 1);
    [e drawPrimitives:(MTLPrimitiveType)7 vertexStart:8 vertexCount:16 instanceCount:1 baseInstance:0];
    const void *pat = c->dyn.ib;
    [e drawPrimitives:(MTLPrimitiveType)7 vertexStart:40 vertexCount:400 instanceCount:1 baseInstance:0];
    TAKE();
    if (on) {
        CHECK(n[NVMTL_OC_QUAD_DRAW] == 2);
        CHECK(pat && pat != appIB && c->dyn.ib == pat && c->dyn.ib_off == 0 && c->dyn.ib32_1 == 2);
        CHECK(c->dyn.topo1 == MTLPrimitiveTypeTriangle + 1 && c->dyn.prov1 == 2);
    } else CHECK(n[NVMTL_OC_QUAD_DRAW] == 0 && c->dyn.ib == appIB);
    // A quad strip, and quads under the other convention, have their own patterns.
    [e drawPrimitives:(MTLPrimitiveType)8 vertexStart:0 vertexCount:10 instanceCount:1 baseInstance:0];
    const void *spat = c->dyn.ib;
    provoke(e, pv, 0);
    [e drawPrimitives:(MTLPrimitiveType)7 vertexStart:0 vertexCount:8 instanceCount:1 baseInstance:0];
    const void *fpat = c->dyn.ib;
    TAKE();
    if (on) CHECK(n[NVMTL_OC_QUAD_DRAW] == 4 && spat != pat && fpat != pat && fpat != spat && spat != appIB && fpat != appIB);
    // Fewer than four vertices are no quad: nothing is drawn or bound.
    [e drawPrimitives:(MTLPrimitiveType)7 vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    TAKE();
    if (on) CHECK(n[NVMTL_OC_QUAD_DRAW] == 4 && c->dyn.ib == fpat);
    // 5. glDrawElements(GL_QUADS): the two quads' indices become two triangles each, keeping the last vertex last.
    provoke(e, pv, 1);
    [e drawIndexedPrimitives:(MTLPrimitiveType)7 indexCount:8 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:32
               instanceCount:1 baseVertex:0 baseInstance:0];
    TAKE();
    if (on) {
        CHECK(n[NVMTL_OC_QUAD_INDEXED] == 1 && c->dyn.ib != appIB && c->dyn.ib != pat && c->dyn.ib32_1 == 1);
        static const uint16_t want[12] = { 10, 11, 13, 11, 12, 13, 20, 21, 23, 21, 22, 23 };
        const uint16_t *got = NULL;
        id ring = (__bridge id)*(void **)ivar(cb, "_e78Ring");
        NSArray *scratch = (__bridge NSArray *)*(void **)ivar(cb, "_scratch");
        for (id s in ring ? @[ ring ] : (scratch ?: @[]))
            if (((nvk_buffer *)ivar(s, "_b"))->buf == c->dyn.ib) got = (const uint16_t *)((const uint8_t *)((nvk_buffer *)ivar(s, "_b"))->map + c->dyn.ib_off);
        if (!got) for (id s in scratch ?: @[])
            if (((nvk_buffer *)ivar(s, "_b"))->buf == c->dyn.ib) got = (const uint16_t *)((const uint8_t *)((nvk_buffer *)ivar(s, "_b"))->map + c->dyn.ib_off);
        CHECK(got && !memcmp(got, want, sizeof want));
        CHECK(!memcmp(idx + 16, quad_src, sizeof quad_src));   // the application's buffer is not written
    } else CHECK(n[NVMTL_OC_QUAD_INDEXED] == 0);
    // Indices that end past the index buffer are not drawn.
    [e drawIndexedPrimitives:(MTLPrimitiveType)7 indexCount:8 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:248
               instanceCount:1 baseVertex:0 baseInstance:0];
    TAKE();
    if (on) CHECK(n[NVMTL_OC_QUAD_INDEXED] == 1);
    // 6. Line loops and polygons were answered NO; a draw with them is refused as before.
    const uint32_t topo = c->dyn.topo1;
    [e drawPrimitives:(MTLPrimitiveType)5 vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:0];
    [e drawPrimitives:(MTLPrimitiveType)9 vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:0];
    CHECK(c->dyn.topo1 == topo);
    [e endEncoding];
    // A second pass starts from the first vertex again, whatever the last pass left.
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    e = [cb renderCommandEncoderWithDescriptor:rp];
    [e setVertexBuffer:vb offset:0 atIndex:1];
    [e setRenderPipelineState:ps];
    CHECK(c->dyn.prov1 == 1);
    if (on) {   // and its quads pick the first-vertex pattern
        [e drawPrimitives:(MTLPrimitiveType)7 vertexStart:0 vertexCount:8 instanceCount:1 baseInstance:0];
        CHECK(c->dyn.ib == fpat);
    }
    [e endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
#undef TAKE
}

// #952: making a pipeline leaves the caller's descriptor as it was given. AppleMetalOpenGLRenderer keeps its built-in
// pipelines in a dictionary keyed by descriptor (GLDDeviceRec::getBuiltinRenderPipelineStateFromDescriptor) and builds
// a new descriptor, equal to the last, for every frame it presents: objectForKey:, and on a miss
// newRenderPipelineStateWithDescriptor:error: then setObject:forKey:. A device that reads colorAttachments[1..7] of
// the caller's descriptor makes Metal create them there, the stored key is then that changed descriptor, and every
// frame misses. Three frames make one pipeline.
static void case_desckey(void) {
    Class F = NSClassFromString(@"BigSurfMTLFunction");
    CHECK(F != Nil); if (!F) return;
    id vf = [F new], ff = [F new];
    NSData *vs = [NSData dataWithBytes:spv_db_vert length:sizeof spv_db_vert], *fs = [NSData dataWithBytes:spv_db_a_frag length:sizeof spv_db_a_frag];
    object_setIvar(vf, class_getInstanceVariable(F, "_spirv"), vs); object_setIvar(ff, class_getInstanceVariable(F, "_spirv"), fs);
    object_setIvar(vf, class_getInstanceVariable(F, "_fname"), @"db_vert"); object_setIvar(ff, class_getInstanceVariable(F, "_fname"), @"db_frag");
    object_setIvar(vf, class_getInstanceVariable(F, "_stage"), @"vertex"); object_setIvar(ff, class_getInstanceVariable(F, "_stage"), @"fragment");
    NSMutableDictionary *cache = [NSMutableDictionary new];
    int made = 0;
    for (int frame = 0; frame < 3; frame++) {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = vf; d.fragmentFunction = ff; d.rasterSampleCount = 1;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        d.vertexDescriptor.attributes[0].format = MTLVertexFormatFloat4; d.vertexDescriptor.attributes[0].bufferIndex = 1;
        d.vertexDescriptor.layouts[1].stride = 16;
        if (cache[d]) continue;
        NSError *e = nil;
        id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:d error:&e];
        CHECK(ps != nil); if (!ps) { fprintf(stderr, "pipeline: %s\n", e.localizedDescription.UTF8String); return; }
        made++; cache[d] = ps;
    }
    CHECK(made == 1);
    CHECK(cache.count == 1);
}

// Exercises newBufferWithBytesNoCopy: across direct host import, Managed (shadow+VRAM when !managed_single via
// NVMTL_MANAGED_SHADOW=1, zero-copy when managed_single), and unaligned copied fallback while an event-gated command
// buffer holds the last reference, verifying the deallocator runs once with the caller's range after GPU retirement (#783).
static void case_nocopy(void) {
    __typeof__(nvmtl_vk_mem_model) *mem_model = dlsym(g_bundle, "nvmtl_vk_mem_model");
    CHECK(mem_model != NULL);
    const nvmtl_mem_model *mm = mem_model ? mem_model() : NULL;
    for (int mode = 0; mode < 3; mode++) {
        void *allocBase = NULL, *clientPtr = NULL;
        const NSUInteger clientLen = mode == 1 ? (1u << 20) : 16384u;
        vm_address_t vmAddr = 0;
        if (mode == 2) {
            CHECK(posix_memalign(&allocBase, 16384, 3 * 16384) == 0 && allocBase != NULL);
            if (!allocBase) return;
            clientPtr = (uint8_t *)allocBase + 64;
        } else {
            CHECK(vm_allocate(mach_task_self(), &vmAddr, clientLen, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
            clientPtr = (void *)vmAddr;
        }
        memset(clientPtr, 0x11, clientLen);

        __block _Atomic unsigned calls = 0;
        __block void *gotPtr = NULL;
        __block NSUInteger gotLen = 0;
        __block uint8_t gotByte0 = 0, gotByte64 = 0;
        __block kern_return_t gotKr = KERN_FAILURE;
        __block __unsafe_unretained id weakView = nil;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        id<MTLSharedEvent> gate = [dev newSharedEvent];
        id<MTLCommandBuffer> cb = nil;

        @autoreleasepool {
            const MTLResourceOptions opt = mode == 1 ? MTLResourceStorageModeManaged : MTLResourceStorageModeShared;
            id<MTLBuffer> nc = [dev newBufferWithBytesNoCopy:clientPtr length:clientLen options:opt
                                                 deallocator:^(void *p, NSUInteger l) {
                if (weakView) {
                    const nvk_buffer *b = ivar(weakView, "_b"), *sh = ivar(weakView, "_shadow");
                    CHECK(!b->buf && !b->map && !b->size && !sh->buf && !sh->map && !sh->size);
                }
                gotPtr = p; gotLen = l;
                if (p && l >= 65) { gotByte0 = *(const uint8_t *)p; gotByte64 = ((const uint8_t *)p)[64]; }
                if (mode == 2) { free((uint8_t *)p - 64); gotKr = KERN_SUCCESS; }
                else gotKr = vm_deallocate(mach_task_self(), (vm_address_t)p, l);
                atomic_fetch_add(&calls, 1);
                dispatch_semaphore_signal(done);
            }];
            CHECK(nc != nil && [nc contents] == clientPtr && [nc length] == clientLen);
            if (!nc) { dispatch_semaphore_signal(done); continue; }
            weakView = nc;
            const nvk_buffer *nb = ivar(nc, "_b"), *sh = ivar(nc, "_shadow");
            void *const hp = *(void **)ivar(nc, "_hostPtr");
            const size_t hl = *(size_t *)ivar(nc, "_hostLen");
            if (mode == 0) {
                CHECK(nb->imported == 1 && !sh->buf && !hp && !hl);
                CHECK([nc setPurgeableState:MTLPurgeableStateVolatile] == MTLPurgeableStateNonVolatile);
                CHECK([nc setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateVolatile);
            } else if (mode == 1 && mm) {
                if (mm->managed_single) CHECK(nb->imported == 1 && !sh->buf && !hp && !hl);
                else CHECK(sh->imported == 1 && sh->map == clientPtr && nb->imported == 0 && !hp && !hl);
            } else if (mode == 2) {
                CHECK(nb->imported == 0 && hp == clientPtr && hl == clientLen);
                CHECK([nc setPurgeableState:MTLPurgeableStateVolatile] == MTLPurgeableStateNonVolatile);
                CHECK([nc setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateNonVolatile);
            }

            cb = [queue commandBuffer];
            [cb encodeWaitForEvent:gate value:1];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit fillBuffer:nc range:NSMakeRange(0, 64) value:0x5a];
            if (mode == 1) [blit synchronizeResource:nc];
            [blit endEncoding];
            if (mode == 2) ((uint8_t *)clientPtr)[0] = 0x5a;
            [cb commit];
            nc = nil;
        }
        // Client reference is gone, but `cb` is still waiting on `gate`: the buffer and its pages must remain live.
        CHECK(cb.status < MTLCommandBufferStatusCompleted && atomic_load(&calls) == 0);
        @autoreleasepool {
            [gate setSignaledValue:1];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
            cb = nil;
        }
        CHECK(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
        weakView = nil;
        CHECK(atomic_load(&calls) == 1 && gotPtr == clientPtr && gotLen == clientLen && gotKr == KERN_SUCCESS);
        // Real Xe2 hardware executes fillBuffer (0x5a at byte 0, 0x11 past the 64-byte fill); xe_noop_drm_shim leaves imported bytes at 0x11.
        CHECK(gotByte64 == 0x11 && (gotByte0 == 0x5a || (mode != 2 && gotByte0 == 0x11)));
    }
    // Refused creations return nil without invoking the deallocator.
    uint8_t page[4096] = { 0 };
    __block unsigned badCalls = 0;
    CHECK([dev newBufferWithBytesNoCopy:page length:0 options:MTLResourceStorageModeShared
                            deallocator:^(void *p, NSUInteger l) { (void)p; (void)l; badCalls++; }] == nil);
    CHECK([dev newBufferWithBytesNoCopy:page length:sizeof page options:MTLResourceStorageModePrivate
                            deallocator:^(void *p, NSUInteger l) { (void)p; (void)l; badCalls++; }] == nil);
    CHECK(badCalls == 0);
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: EarlySubmitTests <BigSurfMTLDriver> events|split|early|pipes|depth|memory|formats|glview|desckey|gldraw|nocopy\n"); return 2; }
    @autoreleasepool {
        if (!(g_bundle = dlopen(argv[1], RTLD_NOW))) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        Class D = NSClassFromString(@"BigSurfMTLDevice");
        if (!D) { fprintf(stderr, "no BigSurfMTLDevice\n"); return 3; }
        dev = class_createInstance(D, 0);   // never initialised: no accelerator port
        queue = [dev newCommandQueue];
        if (!queue) { fprintf(stderr, "no queue (Vulkan backend down?)\n"); return 3; }
        if (!strcmp(argv[2], "events")) case_events();
        else if (!strcmp(argv[2], "split")) case_split();
        else if (!strcmp(argv[2], "early")) case_early();
        else if (!strcmp(argv[2], "pipes")) case_pipes();
        else if (!strcmp(argv[2], "depth")) case_depth();
        else if (!strcmp(argv[2], "formats")) case_formats();
        else if (!strcmp(argv[2], "glview")) case_glview();
        else if (!strcmp(argv[2], "desckey")) case_desckey();
        else if (!strcmp(argv[2], "gldraw")) case_gldraw(!(getenv("NVMTL_GL_NATIVE") && getenv("NVMTL_GL_NATIVE")[0] == '0'));
        else if (!strcmp(argv[2], "memory")) case_memory(!(getenv("NVMTL_UNIFIED") && getenv("NVMTL_UNIFIED")[0] == '0'));
        else if (!strcmp(argv[2], "nocopy")) case_nocopy();
        else { fprintf(stderr, "unknown case %s\n", argv[2]); return 2; }
    }
    fprintf(stderr, "%s: %s\n", argv[2], failures ? "FAILED" : "ok");
    fflush(stderr);
    _exit(failures ? 1 : 0);   // the uninitialised device must not reach its dealloc
}
