// #105 N4: pixel-sampler variants on the NIR route, run on the Mac over the noop xe shim with an uninitialised
// BigSurfMTLDevice (as EarlySubmitTests). The two WindowServer cases the Surface's first nir-fallback boot built from
// SPIR-V: CoreDisplay's ViewportToNDC / GPUPass drawn with a
// pixel-coordinate sampler bound at GPUPass's sampler(0), and MPSImage's sum_rgba_columns dispatched with one bound at
// sampler(0). Each sampler state (nearest and linear, clamp to edge and to zero) makes a variant at its first draw or
// dispatch; under a nir route every variant must be containers (render: both stages; compute: a container pipeline).
//
// Build: xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/PixelRouteTests.m -o PixelRouteTests \
//          -framework Foundation -framework Metal
// Run:   env MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_FALLBACK_LIBRARY_PATH=<userland>/stage/lib \
//          DYLD_INSERT_LIBRARIES=<userland>/stage/lib/libintel_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1 \
//          NVMTL_AIRCACHE=<dir>/aircache NVMTL_LOG_PATH=<dir>/nvmtl.log NVMTL_SHADER_COMPILER=nir|nir-fallback|spirv \
//          ./PixelRouteTests <bundle>/Contents/MacOS/BigSurfMTLDriver <CoreDisplay default.metallib> <MPSImage default.metallib>
// DYLD_LIBRARY_PATH would load the userland's libbigsurf_air2nir.dylib in place of the bundle's (dyld tries its leaf
// name first, even for the plugin's dlopen by path); the fallback path only resolves the shim's libdrm.
// Prints one JSON line; exit 1 when a variant is missing, or (nir routes) is not built from containers, or the #405 B2
// rebind case (NVMTL_OPT) disagrees with bit 0x80, or (PIXEL_SAMPVAR_RUN, #892) a variant was built where the run
// does not expect it. The noop shim executes nothing: no pixel is drawn or read back.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../plugin/nvmtl_early.h"
#include "../plugin/nvmtl_vk.h"
#include "../../SurfinAir/frontend/bsn.h"

static void *ivar(id obj, const char *name)
{
    Ivar v = class_getInstanceVariable(object_getClass(obj), name);
    return v ? (uint8_t *)(__bridge void *)obj + ivar_getOffset(v) : NULL;
}
static id ivarObj(id obj, const char *name)
{
    Ivar v = obj ? class_getInstanceVariable(object_getClass(obj), name) : NULL;
    return v ? object_getIvar(obj, v) : nil;
}
static const char *kind(id fn)   // the module a function holds: "spirv", "container" or "none"
{
    NSData *d = ivarObj(fn, "_spirv"); uint32_t w = 0;
    if (d.length >= 4) memcpy(&w, d.bytes, 4);
    return w == 0x07230203u ? "spirv" : w == 0x434E5342u ? "container" : "none";
}
static int sidecarHas(id fn, uint32_t flag)   // a container whose sidecar carries flag (BSN_SC_HEAP_SET, BSN_SC_TABLE_PUSH)
{
    NSData *d = ivarObj(fn, "_spirv"); const bsn_sidecar *sc = NULL;
    return d && bsn_container_view(d.bytes, d.length, NULL, NULL, NULL, NULL, &sc) == BSN_OK && (sc->flags & flag);
}
static int heapReader(id fn) { return sidecarHas(fn, BSN_SC_HEAP_SET); }   // reads the bindless heap (set 2)
static uint64_t nowNs(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC_RAW, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static id<MTLSamplerState> pixelSampler(id<MTLDevice> dev, BOOL linear, MTLSamplerAddressMode a)
{
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    d.minFilter = d.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    d.sAddressMode = d.tAddressMode = d.rAddressMode = a;
    d.normalizedCoordinates = NO;
    return [dev newSamplerStateWithDescriptor:d];
}
static id<MTLBuffer> zeros(id<MTLDevice> dev) { return [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared]; }
static id<MTLTexture> texture(id<MTLDevice> dev, MTLTextureType type, MTLTextureUsage usage)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:64 height:type == MTLTextureType1DArray ? 1 : 16 mipmapped:NO];
    d.textureType = type; d.usage = usage; d.storageMode = MTLStorageModePrivate;
    if (type == MTLTextureType1DArray) d.arrayLength = 3;
    return [dev newTextureWithDescriptor:d];
}

int main(int argc, char **argv)
{
    if (argc != 4) { fprintf(stderr, "usage: PixelRouteTests <BigSurfMTLDriver> <CoreDisplay metallib> <MPSImage metallib>\n"); return 2; }
    int failures = 0;
    @autoreleasepool {
        void *bundle = dlopen(argv[1], RTLD_NOW);
        if (!bundle) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        id<MTLDevice> dev = class_createInstance(NSClassFromString(@"BigSurfMTLDevice"), 0);   // never initialised
        void **mainDevice = dlsym(bundle, "gNVMTLMainDevice");   // -init sets it; variants are built through it
        if (!mainDevice) { fprintf(stderr, "no gNVMTLMainDevice\n"); return 3; }
        *mainDevice = (__bridge void *)dev;
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        if (!queue) { fprintf(stderr, "no queue (Vulkan backend down?)\n"); return 3; }
        NSError *e = nil;
        id<MTLLibrary> cd = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(argv[2])] error:&e];
        id<MTLLibrary> mps = cd ? [dev newLibraryWithURL:[NSURL fileURLWithPath:@(argv[3])] error:&e] : nil;
        if (!mps) { fprintf(stderr, "library: %s\n", e.description.UTF8String); return 4; }
        const struct { BOOL linear; MTLSamplerAddressMode a; } states[] = {
            { YES, MTLSamplerAddressModeClampToEdge }, { NO, MTLSamplerAddressModeClampToEdge },
            { YES, MTLSamplerAddressModeClampToZero }, { NO, MTLSamplerAddressModeClampToZero } };
        const unsigned nstates = sizeof states / sizeof states[0];
        NSMutableArray *report = [NSMutableArray new];

        // ViewportToNDC / GPUPass, GPUPass with no optional features and with all of them.
        id<MTLFunction> vert = [cd newFunctionWithName:@"ViewportToNDC"];
        id<MTLTexture> target = texture(dev, MTLTextureType2D, MTLTextureUsageRenderTarget);
        id<MTLTexture> image = texture(dev, MTLTextureType2D, MTLTextureUsageShaderRead), lut = texture(dev, MTLTextureType1DArray, MTLTextureUsageShaderRead);
        id<MTLRenderPipelineState> rebindPs = nil;
        for (uint32_t features = 0; features < 2; features++) {
            MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
            const uint32_t v = features ? 0xffffffffu : 0;
            [cv setConstantValue:&v type:MTLDataTypeUInt atIndex:0]; [cv setConstantValue:&v type:MTLDataTypeUInt atIndex:1];
            id<MTLFunction> frag = [cd newFunctionWithName:@"GPUPass" constantValues:cv error:&e];
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vert; pd.fragmentFunction = frag;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
            id<MTLRenderPipelineState> ps = frag ? [dev newRenderPipelineStateWithDescriptor:pd error:&e] : nil;
            if (!ps) { failures++; fprintf(stderr, "GPUPass %u: %s\n", features, e.description.UTF8String); continue; }
            if (!features) rebindPs = ps;
            for (unsigned i = 0; i < nstates; i++) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
                rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:ps];
                for (NSUInteger b = 0; b < 6; b++) { [enc setVertexBuffer:zeros(dev) offset:0 atIndex:b]; [enc setFragmentBuffer:zeros(dev) offset:0 atIndex:b]; }
                [enc setFragmentTexture:image atIndex:0]; [enc setFragmentTexture:lut atIndex:1];
                [enc setFragmentSamplerState:pixelSampler(dev, states[i].linear, states[i].a) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            }
            NSDictionary *variants = ivarObj(ps, "_samplerVariants");
            unsigned containers = 0, built = 0;
            for (id k in variants) {
                id sel = variants[k]; if (sel == [NSNull null]) continue;
                built++;
                const char *kv = kind(ivarObj(sel, "_linkedVert")), *kf = kind(ivarObj(sel, "_linkedFrag"));
                containers += !strcmp(kv, "container") && !strcmp(kf, "container");
                [report addObject:[NSString stringWithFormat:@"{\"pipeline\": \"ViewportToNDC/GPUPass\", \"features\": %u, \"vertex\": \"%s\", \"fragment\": \"%s\"}", features, kv, kf]];
            }
            if (built != nstates) failures++;
            if (getenv("NVMTL_SHADER_COMPILER") && strcmp(getenv("NVMTL_SHADER_COMPILER"), "spirv") && containers != built) failures++;
        }

        // #892: the GPUPass variants above by where they were built. PIXEL_SAMPVAR_RUN=1 (an empty sampvar/ folder):
        // every one in its draw. PIXEL_SAMPVAR_RUN=2 (the same folder after run 1) under bigsurf-metal-opt 0x8000: every
        // one by its pipeline's creation, none in a draw; without the bit the utility-queue prebuild races the draws.
        {
            void (*peek)(uint64_t *) = (void (*)(uint64_t *))dlsym(bundle, "nvmtl_sampvar_peek");
            uint64_t sv[5] = { 0 }; if (peek) peek(sv); else failures++;
            const unsigned long o = getenv("NVMTL_OPT") ? strtoul(getenv("NVMTL_OPT"), NULL, 0) : 0;
            const int run = getenv("PIXEL_SAMPVAR_RUN") ? atoi(getenv("PIXEL_SAMPVAR_RUN")) : 0;
            [report addObject:[NSString stringWithFormat:@"{\"case\": \"sampvar\", \"opt\": \"0x%lx\", \"run\": %d, \"built_in_draws\": %llu, "
                                "\"draw_build_ms\": %.2f, \"with_pipeline\": %llu, \"prebuilt\": %llu}", o, run, sv[0], sv[1] / 1e6, sv[3], sv[4]]];
            if (run == 1 && (sv[0] != 2 * nstates || sv[3] || sv[4])) failures++;
            if (run == 2 && (o & 0x8000) && (sv[0] || sv[3] != 2 * nstates || sv[4])) failures++;
        }

        // #405 B2: GPUPass drawn 46 times in one encoder with texture(0) rebound to one of four views at every draw.
        // Under bigsurf-metal-opt 0x80 a nir route compiles GPUPass's textures as heap reads, so a rebind changes only
        // the table and the encoder takes the first draw's two sets; otherwise each rebind makes a fragment set.
        const unsigned long opt = getenv("NVMTL_OPT") ? strtoul(getenv("NVMTL_OPT"), NULL, 0) : 0;
        const int nirRoute = getenv("NVMTL_SHADER_COMPILER") && strcmp(getenv("NVMTL_SHADER_COMPILER"), "spirv");
        if (rebindPs) {
            enum { DRAWS = 46 };
            id<MTLTexture> views[4]; for (int i = 0; i < 4; i++) views[i] = texture(dev, MTLTextureType2D, MTLTextureUsageShaderRead);
            id<MTLSamplerState> smp = pixelSampler(dev, states[0].linear, states[0].a);
            id<MTLBuffer> zb = zeros(dev);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            const nvk_cmdbuf *c = ivar(cb, "_c");
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:rebindPs];
            for (NSUInteger b = 0; b < 6; b++) { [enc setVertexBuffer:zb offset:0 atIndex:b]; [enc setFragmentBuffer:zb offset:0 atIndex:b]; }
            [enc setFragmentTexture:lut atIndex:1]; [enc setFragmentSamplerState:smp atIndex:0];
            for (int d = 0; d < DRAWS; d++) {
                [enc setFragmentTexture:views[d & 3] atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding];
            const unsigned sets = c->set_taken, updates = c->upd_calls, tables = c->address_count, miss = c->heap_miss, skipped = c->skipped;
            [cb commit]; [cb waitUntilCompleted];
            int heap = 0; NSDictionary *variants = ivarObj(rebindPs, "_samplerVariants");
            for (id k in variants) { id sel = variants[k]; if (sel != [NSNull null]) heap |= heapReader(ivarObj(sel, "_linkedFrag")); }
            [report addObject:[NSString stringWithFormat:@"{\"case\": \"rebind\", \"opt\": \"0x%lx\", \"draws\": %d, \"heap_fragment\": %d, "
                                "\"sets\": %u, \"updates\": %u, \"tables\": %u, \"heap_miss\": %u, \"skipped\": %u}", opt, DRAWS, heap, sets, updates, tables, miss, skipped]];
            if (skipped || miss) failures++;
            if (nirRoute && (opt & 0x80) && (!heap || sets > 2)) failures++;
            if (!(opt & 0x80) && heap) failures++;
        }
        // #405 B4: only the fragment sampler changes between draws (four normalized-coordinate states, so the variant
        // stays the same). Under 0x200 a nir route's GPUPass reads sampler(0) from the sampler heap at the slot the table
        // carries, so the encoder keeps the first draw's sets and each draw writes one table; otherwise each sampler
        // change makes a fragment set.
        if (rebindPs) {
            enum { SDRAWS = 46 };
            id<MTLSamplerState> smps[4];
            for (int i = 0; i < 4; i++) {
                MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
                d.minFilter = d.magFilter = i & 1 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
                d.sAddressMode = d.tAddressMode = d.rAddressMode = i & 2 ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
                smps[i] = [dev newSamplerStateWithDescriptor:d];
            }
            id<MTLBuffer> zb = zeros(dev);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            const nvk_cmdbuf *c = ivar(cb, "_c");
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:rebindPs];
            for (NSUInteger b = 0; b < 6; b++) { [enc setVertexBuffer:zb offset:0 atIndex:b]; [enc setFragmentBuffer:zb offset:0 atIndex:b]; }
            [enc setFragmentTexture:image atIndex:0]; [enc setFragmentTexture:lut atIndex:1];
            const uint64_t t0 = nowNs();
            for (int d = 0; d < SDRAWS; d++) {
                [enc setFragmentSamplerState:smps[d & 3] atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            const uint64_t ns = nowNs() - t0;
            [enc endEncoding];
            const unsigned sets = c->set_taken, updates = c->upd_calls, tables = c->address_count, skipped = c->skipped;
            [cb commit]; [cb waitUntilCompleted];
            int sheap = sidecarHas(ivarObj(rebindPs, "_linkedFrag"), BSN_SC_SAMPLER_HEAP); NSDictionary *variants = ivarObj(rebindPs, "_samplerVariants");
            for (id k in variants) { id sel = variants[k]; if (sel != [NSNull null]) sheap |= sidecarHas(ivarObj(sel, "_linkedFrag"), BSN_SC_SAMPLER_HEAP); }
            [report addObject:[NSString stringWithFormat:@"{\"case\": \"sampler\", \"opt\": \"0x%lx\", \"draws\": %d, \"sampler_heap_fragment\": %d, "
                                "\"sets\": %u, \"updates\": %u, \"tables\": %u, \"skipped\": %u, \"ns_per_draw\": %.0f}",
                                opt, SDRAWS, sheap, sets, updates, tables, skipped, (double)ns / SDRAWS]];
            if (skipped) failures++;
            if (nirRoute && (opt & 0x200) && (!sheap || sets > 2 || tables > SDRAWS + 2)) failures++;
            if (!(opt & 0x200) && (sheap || sets < SDRAWS)) failures++;
        }
        // #405 B3: only buffer offsets change between draws, so each draw needs a new table (ViewportToNDC reads its
        // buffers through it; GPUPass reads none). Under 0x100 a nir route's vertex container reads the table through
        // the pushed address, so no draw makes a set and a draw costs one 8-byte push (two when 0x80 makes GPUPass read
        // its texture slots from the table, whose fragment buffer moved too); with 0x40 the unchanged sets and
        // offsets are not bound again (at most one bind per encoder). Otherwise every draw binds new dynamic offsets.
        if (rebindPs) {
            enum { ODRAWS = 1000 };
            id<MTLSamplerState> smp = pixelSampler(dev, states[0].linear, states[0].a);
            id<MTLBuffer> zb = [dev newBufferWithLength:ODRAWS * 256 + 4096 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            const nvk_cmdbuf *c = ivar(cb, "_c");
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:rebindPs];
            for (NSUInteger b = 0; b < 6; b++) { [enc setVertexBuffer:zb offset:0 atIndex:b]; [enc setFragmentBuffer:zb offset:0 atIndex:b]; }
            [enc setFragmentTexture:image atIndex:0]; [enc setFragmentTexture:lut atIndex:1]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            const unsigned sets0 = c->set_taken, binds0 = c->bind_calls, push0 = c->push_calls, tables0 = c->address_count;
            const uint64_t pbytes0 = c->push_bytes, t0 = nowNs();
            for (int d = 1; d <= ODRAWS; d++) {
                [enc setVertexBufferOffset:(NSUInteger)d * 256 atIndex:0]; [enc setFragmentBufferOffset:(NSUInteger)d * 256 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            const uint64_t ns = nowNs() - t0;
            [enc endEncoding];
            const unsigned sets = c->set_taken - sets0, binds = c->bind_calls - binds0, push = c->push_calls - push0, tables = c->address_count - tables0;
            const uint64_t pbytes = c->push_bytes - pbytes0; const unsigned skipped = c->skipped;
            [cb commit]; [cb waitUntilCompleted];
            int tpush = 0; NSDictionary *variants = ivarObj(rebindPs, "_samplerVariants");
            for (id k in variants) { id sel = variants[k]; if (sel != [NSNull null]) tpush |= sidecarHas(ivarObj(sel, "_linkedVert"), BSN_SC_TABLE_PUSH); }
            [report addObject:[NSString stringWithFormat:@"{\"case\": \"offsets\", \"opt\": \"0x%lx\", \"draws\": %d, \"push_vertex\": %d, "
                                "\"sets\": %u, \"binds\": %u, \"pushes\": %u, \"push_bytes\": %llu, \"tables\": %u, \"skipped\": %u, \"ns_per_draw\": %.0f}",
                                opt, ODRAWS, tpush, sets, binds, push, (unsigned long long)pbytes, tables, skipped, (double)ns / ODRAWS]];
            if (skipped) failures++;
            if (nirRoute && (opt & 0x100) && (!tpush || sets || push < ODRAWS || push > 2 * ODRAWS || pbytes != 8ull * push)) failures++;
            if (nirRoute && (opt & 0x140) == 0x140 && binds > 1) failures++;
            if (!(opt & 0x100) && (tpush || push)) failures++;
            if (!(opt & 0x100) && binds < ODRAWS) failures++;
        }
        // #667: the same pipeline over CBS command buffers of DRAWS draws each, nothing rebound between draws. Without
        // NVMTL_EMPTY no stage is bound the shared empty set (it left the menu and glass materials plain white on the
        // Surface): each stage takes its own set at its first draw in a command buffer and keeps it for the others.
        if (rebindPs) {
            enum { CBS = 8, CDRAWS = 4 };
            id<MTLSamplerState> smp = pixelSampler(dev, states[0].linear, states[0].a);
            id<MTLBuffer> zb = zeros(dev);
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            unsigned sets = 0, first = 0, empty = 0, binds = 0, skipped = 0;
            for (int b = 0; b < CBS; b++) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                const nvk_cmdbuf *c = ivar(cb, "_c");
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:rebindPs];
                for (NSUInteger i = 0; i < 6; i++) { [enc setVertexBuffer:zb offset:0 atIndex:i]; [enc setFragmentBuffer:zb offset:0 atIndex:i]; }
                [enc setFragmentTexture:image atIndex:0]; [enc setFragmentTexture:lut atIndex:1]; [enc setFragmentSamplerState:smp atIndex:0];
                for (int d = 0; d < CDRAWS; d++) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
                sets += c->set_taken; first += c->set_first; empty += c->set_empty; binds += c->bind_calls; skipped += c->skipped;
                [cb commit]; [cb waitUntilCompleted];
            }
            [report addObject:[NSString stringWithFormat:@"{\"case\": \"cbs\", \"opt\": \"0x%lx\", \"cbs\": %d, \"draws\": %d, \"sets\": %u, "
                                "\"first_sets\": %u, \"empty_stages\": %u, \"binds\": %u, \"skipped\": %u}", opt, CBS, CBS * CDRAWS, sets, first, empty, binds, skipped]];
            if (skipped || first > sets) failures++;
            // #667 NVMTL_EMPTY=M (nvmtl_empty_set.h): under 0x1c0 on a nir route both stages of this MPS pipeline read
            // nothing from their sets (class V or F, bsn, plain), so each takes the empty set when its stage bit, 0x04
            // and 0x10 are all in M, and then makes no set; without NVMTL_EMPTY no stage is given the empty set.
            const char *em = getenv("NVMTL_EMPTY");
            const unsigned long m = em ? strtoul(em, NULL, 0) : 0;
            const int capable = em && nirRoute && (opt & 0x1c0) == 0x1c0 && (m & 0x14) == 0x14;
            const unsigned nst = capable ? (unsigned)((m & 1) != 0) + (unsigned)((m & 2) != 0) : 0;
            if (empty != nst * CBS * CDRAWS) failures++;
            if (capable && sets != (2 - nst) * CBS) failures++;
            if ((opt & 0x40) && sets > 2 * CBS) failures++;
        }

        // sum_rgba_columns with a pixel-coordinate sampler at sampler(0).
        id<MTLFunction> kfn = [mps newFunctionWithName:@"sum_rgba_columns"];
        id<MTLComputePipelineState> cps = kfn ? [dev newComputePipelineStateWithFunction:kfn error:&e] : nil;
        if (!cps) { failures++; fprintf(stderr, "sum_rgba_columns: %s\n", e.description.UTF8String); }
        id<MTLTexture> dest = texture(dev, MTLTextureType2D, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
        for (unsigned i = 0; cps && i < nstates; i++) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc setTexture:image atIndex:0]; [enc setTexture:dest atIndex:1];
            [enc setBuffer:zeros(dev) offset:0 atIndex:0];
            [enc setSamplerState:pixelSampler(dev, states[i].linear, states[i].a) atIndex:0];
            [enc dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        }
        NSDictionary *cvars = cps ? ivarObj(cps, "_samplerVariants") : nil;
        unsigned cbuilt = 0, ccontainers = 0;
        for (id k in cvars) {
            id sel = cvars[k]; if (sel == [NSNull null]) continue;
            cbuilt++;
            const nvk_pipeline *p = ivar(sel, "_p");
            ccontainers += p && p->bsn != NULL;
            [report addObject:[NSString stringWithFormat:@"{\"pipeline\": \"sum_rgba_columns\", \"module\": \"%s\"}", p && p->bsn ? "container" : "spirv"]];
        }
        if (cps && cbuilt != nstates) failures++;
        if (getenv("NVMTL_SHADER_COMPILER") && strcmp(getenv("NVMTL_SHADER_COMPILER"), "spirv") && ccontainers != cbuilt) failures++;
        printf("{\"route\": \"%s\", \"base_vertex\": \"%s\", \"variants\": [%s], \"failures\": %d}\n", getenv("NVMTL_SHADER_COMPILER") ?: "spirv",
               kind(vert), [report componentsJoinedByString:@", "].UTF8String, failures);
        fflush(stdout);
        _exit(failures ? 1 : 0);   // inside the pool: the uninitialised device must not reach its dealloc
    }
}
