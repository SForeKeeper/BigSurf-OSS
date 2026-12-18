// #421 / #416: what the plugin's Objective-C encoder and commit cost per bind, per encoder and per commit, on the
// Mac, in heap allocations on the encoding thread (counted through libmalloc's malloc_logger hook, so only that
// thread's allocations between two points) and in the work commitAndWaitUntilSubmitted leaves to other threads. The
// bundle is loaded as EarlySubmitTests loads it, over the xe noop shim; the device is an uninitialised
// BigSurfMTLDevice instance.
//
// Workload (WindowServer-like): one command buffer of ENC render encoders; each loads an IOSurface target (the
// surface input check and a dirty-rect record) and binds TEX IOSurface textures to the fragment stage (one surface
// input check each), then one blit encoder copies into two regions of a surface (bounded dirty rects). Another queue
// has committed surface writes first, so the pending-write map is not empty.
//
// Build:
//   xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/EncodeCostTests.m -o EncodeCostTests \
//     -framework Foundation -framework Metal -framework IOSurface
// For attribution, slow encode/draw or sampled pass cases, compile DiagnosticBootDouble.c with the same target
// and -fblocks -dynamiclib. Prepend it to DYLD_INSERT_LIBRARIES and set BS_TEST_BOOTARGS=bigsurf-gpu-stats=1.
// gates-off, gates-stats, gates-trace and gates-stats-trace also use this double and separate temporary
// NVMTL_PASSTIME_REQUEST and NVMTL_LOG_PATH files. Their names select the expected outcomes only.
// Run (one process per case):
//   ENV="MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1"
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver encode     # rects and allocation counts
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver commit     # scheduled handlers at commitAndWaitUntilSubmitted
//   env $ENV NVMTL_OPT=0x20 ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver commitdrop   # #416 deadlock, below
//   env $ENV [NVMTL_OPT=x] ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver draw   # #405 the draw path, below
//   env $ENV [NVMTL_OPT=x] ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver heap   # #405 B2 heap slot lifetime
//   env $ENV [NVMTL_OPT=x] ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver statics   # #460 static samplers, empty stage, lifetime
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver planes   # #441 bi-planar surfaces, below
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver readonly # #676 surfaces mapped read-only, below
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver eperm    # #676 a refused userptr bind, below
//   env $ENV NVMTL_OPT=0x3ff ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver attrib   # #334 encode attribution, below
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver slowenc   # #880 the slowest encode's record
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver slowdraws # #880 its draws: scope, parts, longest
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver execsplit   # #416 the queue submit's span, below
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver fixindex    # #971 the GL renderer's per-draw dispatch, below
//   env $ENV NVMTL_PASSTIME_REQUEST=<dir>/req NVMTL_LOG_PATH=<dir>/nvmtl.log ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver sampled
//                                                         # #920 the pass timer's sample in WindowServer, below
//   env $ENV NVMTL_PASSTIME_REQUEST=<dir>/req NVMTL_LOG_PATH=<dir>/nvmtl.log ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver fnpass
//                                                         # #923 the passes that start with fixed_frag_lph_cph Xh
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver clock       # #334 (DYLD_INSERT_LIBRARIES=<shim>:libclockcount.dylib) no continuous-clock read per draw, below
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver locks       # #1045 (DYLD_INSERT_LIBRARIES=<shim>:liblockcount.dylib) the class lock on binds and submits, below
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver feedback    # #1045 feedback-loop barriers follow the aliasing slot, below
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver fencekeep   # #1045 pool reuse on the fence, no witness, below
//   env $ENV ./EncodeCostTests <bundle>/Contents/MacOS/BigSurfMTLDriver threads     # #1045 commits from several threads keep each queue's order, below
// Prints one JSON line per case on stdout; exits 0 when every check holds. With MAX_BIND=x / MAX_ENC=x the encode case
// also fails when binds / encoders allocate more than x times each on average (after #421: MAX_BIND=0.1 MAX_ENC=16;
// before it 1.04 and 25).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "../plugin/nvmtl_dirty_rect.h"
#include "../plugin/nvmtl_vk.h"
#include "../plugin/nvmtl_spirv_mask.h"
#include "../plugin/nvmtl_shader_route.h"
#include "drawbench_spv.h"
#include <time.h>

typedef void(malloc_logger_t)(uint32_t type, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t result, uint32_t skip);
extern malloc_logger_t *malloc_logger;   // libsystem_malloc: called on every allocation and free when set
enum { LOG_ALLOCATE = 2 };
static pthread_t g_counted;
static _Atomic unsigned long g_allocs;
static void count_alloc(uint32_t type, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t result, uint32_t skip)
{
    (void)a1; (void)a2; (void)a3; (void)result; (void)skip;
    if ((type & LOG_ALLOCATE) && pthread_equal(pthread_self(), g_counted)) atomic_fetch_add_explicit(&g_allocs, 1, memory_order_relaxed);
}
static unsigned long allocs(void) { return atomic_load_explicit(&g_allocs, memory_order_relaxed); }
// #405 E: resource-set adds on the encoding thread, through the bundle's own -[BigSurfMTLResSet addObject:].
static _Atomic unsigned long g_adds;
static void (*g_add_imp)(id, SEL, id);
static void counted_add(id self, SEL cmd, id o)
{
    if (pthread_equal(pthread_self(), g_counted)) atomic_fetch_add_explicit(&g_adds, 1, memory_order_relaxed);
    g_add_imp(self, cmd, o);
}

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue, other;

static void *ivar(id obj, const char *name) {
    Ivar v = class_getInstanceVariable(object_getClass(obj), name);
    if (!v) { fprintf(stderr, "no ivar %s\n", name); _exit(3); }
    return (uint8_t *)(__bridge void *)obj + ivar_getOffset(v);
}
static IOSurfaceRef surface(int w, int h) {
    return IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @(0x42475241) /* 'BGRA' */ });
}
static id<MTLTexture> surface_texture(IOSurfaceRef s, int w, int h) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td iosurface:s plane:0];
}
static MTLRenderPassDescriptor *load_pass(id<MTLTexture> t) {
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    return rp;
}
static int env_int(const char *n, int d) { const char *v = getenv(n); return v ? atoi(v) : d; }

static void case_encode(void) {
    enum { W = 256, H = 128 };
    const int ENC = env_int("ENC", 8), TEX = env_int("TEX", 6);
    id<MTLTexture> target = surface_texture(surface(W, H), W, H), blitDst = surface_texture(surface(W, H), W, H);
    NSMutableArray<id<MTLTexture>> *tex = [NSMutableArray new];
    for (int i = 0; i < TEX; i++) [tex addObject:surface_texture(surface(64, 64), 64, 64)];
    MTLTextureDescriptor *pd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    pd.storageMode = MTLStorageModePrivate; pd.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> src = [dev newTextureWithDescriptor:pd];
    // another queue writes the input surfaces and a third surface; a later buffer of ours writes them too
    for (id<MTLCommandQueue> q in @[ other, queue ]) {
        id<MTLCommandBuffer> w = [q commandBuffer];
        for (id<MTLTexture> t in tex) [[w renderCommandEncoderWithDescriptor:load_pass(t)] endEncoding];
        [w commit]; [w waitUntilCompleted];
    }
    id<MTLCommandBuffer> keep = [other commandBuffer];   // left committed on the other queue while ours encodes
    [[keep renderCommandEncoderWithDescriptor:load_pass(tex[0])] endEncoding];
    [keep commit];

    // warm-up buffer: first-use allocations (caches, rings, set growth) are not per-encoder costs
    for (int round = 0; round < 2; round++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        unsigned long encA = 0, bindA = 0, binds = 0;
        g_counted = pthread_self();
        for (int e = 0; e < ENC; e++) {
            const unsigned long a0 = allocs();
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:load_pass(target)];
            for (int i = 0; i < TEX; i++) {
                const unsigned long b0 = allocs();
                [enc setFragmentTexture:tex[(e + i) % TEX] atIndex:(NSUInteger)i];
                bindA += allocs() - b0; binds++;
            }
            [enc endEncoding];
            encA += allocs() - a0;
        }
        const unsigned long blit0 = allocs();
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(30, 40, 1)
                  toTexture:blitDst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(10, 20, 0)];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                  toTexture:blitDst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(100, 4, 0)];
        [bl endEncoding];
        const unsigned long blitA = allocs() - blit0;
        g_counted = (pthread_t)0;
        // what the buffer will read back: the render target whole, the blit target the union of its two copies
        // (a bundle from before #421 keeps them in an NSMapTable of NSValues)
        const char *enc = ivar_getTypeEncoding(class_getInstanceVariable(object_getClass(cb), "_surfRects"));
        nvmtl_rect tr, br; unsigned nr;
        if (enc && enc[0] == '@') {
            NSMapTable *m = *(__unsafe_unretained NSMapTable **)ivar(cb, "_surfRects");
            [(NSValue *)[m objectForKey:target] getValue:&tr size:sizeof tr]; [(NSValue *)[m objectForKey:blitDst] getValue:&br size:sizeof br];
            nr = (unsigned)m.count;
        } else {
            const nvmtl_rect_tab *rt = (const nvmtl_rect_tab *)ivar(cb, "_surfRects");
            tr = nvmtl_rect_tab_get(rt, (__bridge const void *)target); br = nvmtl_rect_tab_get(rt, (__bridge const void *)blitDst); nr = rt->n;
        }
        CHECK(nr == 2);
        CHECK(nvmtl_rect_is_empty(tr));   // listed, nothing drawn: its passes are bounded and empty
        CHECK(br.x0 == 10 && br.y0 == 4 && br.x1 == 108 && br.y1 == 60);
        [cb commit]; [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted);
        if (round) {
            printf("{\"case\":\"encode\",\"encoders\":%d,\"binds\":%lu,\"allocs_per_encoder\":%.2f,\"allocs_per_bind\":%.2f,\"blit_allocs\":%lu}\n",
                   ENC, binds, (double)encA / ENC, (double)bindA / binds, blitA);
            const char *mb = getenv("MAX_BIND"), *me = getenv("MAX_ENC");
            if (mb) CHECK((double)bindA / binds <= atof(mb));
            if (me) CHECK((double)encA / ENC <= atof(me));
        }
    }
    [keep waitUntilCompleted];
}

// commitAndWaitUntilSubmitted: the scheduled handler has run when it returns (both ways), and where it ran.
static void case_commit(void) {
    enum { N = 50 };
    IOSurfaceRef s = surface(64, 64);
    id<MTLTexture> t = surface_texture(s, 64, 64);
    __block unsigned ranBefore = 0, onCaller = 0;
    for (int i = 0; i < N; i++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        __block int ran = 0; pthread_t caller = pthread_self();
        [cb addScheduledHandler:^(id<MTLCommandBuffer> b) {
            ran = 1; if (pthread_equal(pthread_self(), caller)) onCaller++;
            CHECK(b.status >= MTLCommandBufferStatusScheduled);
        }];
        [[cb renderCommandEncoderWithDescriptor:load_pass(t)] endEncoding];
        CHECK([cb respondsToSelector:@selector(commitAndWaitUntilSubmitted)]);
        BOOL ok = ((BOOL (*)(id, SEL))objc_msgSend)(cb, @selector(commitAndWaitUntilSubmitted));
        CHECK(ok);
        if (ran) ranBefore++;
        [cb waitUntilCompleted];
    }
    CHECK(ranBefore == N);
    printf("{\"case\":\"commit\",\"buffers\":%d,\"handler_ran_before_return\":%u,\"handler_on_committing_thread\":%u}\n", N, ranBefore, onCaller);
}

// #416 deadlock (WindowServer, bit 0x20): commitAndWaitUntilSubmitted while the callback order queue is still running
// an earlier command buffer's completed handler and that block holds the earlier buffer's last reference, so its end
// runs -[BigSurfMTLCommandBuffer dealloc], which takes the class lock. Each round waits until that handler has started
// before committing. A hang fails the case after 20 s instead of blocking the run.
static void case_commitdrop(void) {
    enum { N = 100 };
    IOSurfaceRef s = surface(64, 64);
    id<MTLTexture> t = surface_texture(s, 64, 64);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block unsigned rounds = 0, ranBefore = 0;
    [NSThread detachNewThreadWithBlock:^{
        dispatch_semaphore_t started = dispatch_semaphore_create(0);
        for (int i = 0; i < N; i++) {
            @autoreleasepool {
                id<MTLCommandBuffer> prev = [queue commandBuffer];
                [prev addCompletedHandler:^(id<MTLCommandBuffer> b) { (void)b; dispatch_semaphore_signal(started); usleep(5000); }];
                [[prev renderCommandEncoderWithDescriptor:load_pass(t)] endEncoding];
                [prev commit];
            }
            dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
            @autoreleasepool {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                __block int ran = 0;
                [cb addScheduledHandler:^(id<MTLCommandBuffer> b) { (void)b; ran = 1; }];
                [[cb renderCommandEncoderWithDescriptor:load_pass(t)] endEncoding];
                CHECK(((BOOL (*)(id, SEL))objc_msgSend)(cb, @selector(commitAndWaitUntilSubmitted)));
                if (ran) ranBefore++;
                [cb waitUntilCompleted];
            }
            rounds++;
        }
        dispatch_semaphore_signal(done);
    }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC))) {
        printf("{\"case\":\"commitdrop\",\"buffers\":%d,\"rounds\":%u,\"hung\":1}\nFAIL commitdrop: no progress for 20 s\n", N, rounds);
        fflush(stdout); _exit(1);
    }
    CHECK(ranBefore == N);
    printf("{\"case\":\"commitdrop\",\"buffers\":%d,\"rounds\":%u,\"handler_ran_before_return\":%u,\"hung\":0}\n", N, rounds, ranBefore);
}

// #405: the Objective-C draw path (nvmtlBindSamplerPipeline, nvmtl_bind_embedded, nvmtl_vk_cmd_bind_set) with
// drawbench's pipelines and CoreAnimation's pattern: CBS command buffers of one render encoder of DRAWS draws; per draw the vertex
// buffer offset advances and one fragment texture out of four is bound. The pipeline carries functions (no static
// samplers, no argument buffers), so the draws reach the per-stage embedded lookups. Per draw: ns (the draw calls
// only, under Rosetta), heap allocations, resource-set adds (the bind calls' own adds included), and the command
// buffer's descriptor counters (nvk_cmdbuf, #405 B1). MAX_ADDS=x fails the case above x per draw.
// The drawbench pipeline (drawbench_spv.h) as a BigSurfMTLRenderPipelineState drawing into target's format.
static id db_pipeline(__typeof__(nvmtl_vk_pipeline_create_rt) *create_rt, id<MTLTexture> target) {
    nvk_rt rt; memset(&rt, 0, sizeof rt);
    rt.ncol = 1; rt.cfmt[0] = ((nvk_image *)ivar(target, "_i"))->fmt;
    rt.blend[0] = (nvk_blend_state){ 1, 1, 7, 0, 1, 7, 0, 0xf };
    nvk_vertex_input vin; memset(&vin, 0, sizeof vin);
    vin.nattr = 1; vin.attr[0].location = 0; vin.attr[0].buffer = 1; vin.attr[0].mtlfmt = 31 /* MTLVertexFormatFloat4 */;
    vin.layout[1].stride = 16; vin.layout[1].step = 1; vin.layout[1].rate = 1;
    Class P = NSClassFromString(@"BigSurfMTLRenderPipelineState"), F = NSClassFromString(@"BigSurfMTLFunction");
    id ps = [P new];
    CHECK(!create_rt(spv_db_vert, sizeof spv_db_vert, spv_db_a_frag, sizeof spv_db_a_frag, &rt, &vin, 1, NULL, ivar(ps, "_p")));
    id vf = [F new], ff = [F new];
    object_setIvar(vf, class_getInstanceVariable(F, "_spirv"), [NSData dataWithBytes:spv_db_vert length:sizeof spv_db_vert]);
    object_setIvar(ff, class_getInstanceVariable(F, "_spirv"), [NSData dataWithBytes:spv_db_a_frag length:sizeof spv_db_a_frag]);
    object_setIvar(ps, class_getInstanceVariable(P, "_linkedVert"), vf);
    object_setIvar(ps, class_getInstanceVariable(P, "_linkedFrag"), ff);
    return ps;
}

// #460: the draw path's per-stage fast forms of a pipeline's static samplers (nvmtl_bind_embedded_ps): a stage with
// static samplers binds them from the pipeline's C arrays at every draw after the first, and a stage with none touches
// nothing (_embNone). Pipeline A has one static sampler on each stage, pipeline B one on the vertex stage and an empty
// fragment stage; the stages hold containers whose sidecars list the samplers (rule R6), over drawbench's Vulkan
// pipeline. Before each draw the app binds its own sampler at the fragment static slot: after a draw of A that slot
// holds A's static sampler, after a draw of B the app's. The test then drops its last reference to A while the command
// buffer that drew with it is still encoding: A and its static samplers stay alive (the command buffer's resource set
// holds them) until the buffer has completed and is released.
typedef struct { uint8_t kind; void *h; size_t off; size_t size; uint64_t address; } test_slot;   // nvmtl_vk.c nvmtl_slot
static void *samp_slot(const nvk_cmdbuf *c, unsigned set, unsigned i)
{ return c->table ? ((const test_slot *)c->table)[set * NVMTL_NBIND + NVMTL_NBUF + NVMTL_NTEX + i].h : NULL; }
static NSData *samp_container(uint32_t stage, uint32_t nsamp, uint32_t slot)   // as ShaderRouteTests' container()
{
    const size_t so = (sizeof(bsn_container_header) + 7) & ~(size_t)7, sz = sizeof(bsn_sidecar) + nsamp * sizeof(bsn_sampler);
    NSMutableData *d = [NSMutableData dataWithLength:so + sz];
    uint8_t *b = d.mutableBytes;
    bsn_container_header *h = (bsn_container_header *)b;
    h->magic = BSN_CONTAINER_MAGIC; h->version = BSN_CONTAINER_VERSION; h->header_size = sizeof *h; h->stage = stage;
    h->nir_offset = sizeof *h; h->sidecar_offset = so; h->sidecar_size = sz;
    bsn_sidecar *sc = (bsn_sidecar *)(b + so);
    sc->version = BSN_SIDECAR_VERSION; sc->size = sizeof *sc; sc->stage = stage; sc->set = stage == BSN_STAGE_FRAGMENT;
    snprintf(sc->entry, sizeof sc->entry, "main0");
    if (nsamp) {
        sc->n_samplers = nsamp; sc->samplers_offset = sizeof *sc;
        bsn_sampler *sm = (bsn_sampler *)((uint8_t *)sc + sc->samplers_offset);
        sm[0].slot = slot; sm[0].address[0] = sm[0].address[1] = sm[0].address[2] = 2; sm[0].min_linear = sm[0].mag_linear = 1;
        sm[0].compare = 8; sm[0].max_lod = 1000;
    }
    return d;
}
static void stage_blobs(id ps, NSData *v, NSData *f) {
    Class F = NSClassFromString(@"BigSurfMTLFunction");
    object_setIvar(*(__unsafe_unretained id *)ivar(ps, "_linkedVert"), class_getInstanceVariable(F, "_spirv"), v);
    object_setIvar(*(__unsafe_unretained id *)ivar(ps, "_linkedFrag"), class_getInstanceVariable(F, "_spirv"), f);
}
static void *static_handle(id ps, int stage) {   // the nvk sampler handle of the stage's first static sampler
    NSArray *__unsafe_unretained *lists = (NSArray *__unsafe_unretained *)ivar(ps, "_embSamp");
    id s = lists[stage].count ? lists[stage][0][1] : nil;
    return s ? ((nvk_sampler *)ivar(s, "_s"))->s : NULL;
}
static void case_statics(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    void **mainDevice = dlsym(RTLD_DEFAULT, "gNVMTLMainDevice");
    CHECK(create_rt && mainDevice); if (!create_rt || !mainDevice) return;
    if (!*mainDevice) *mainDevice = (__bridge void *)dev;   // static samplers are made on the plugin's device
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    td.width = td.height = 64; td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    id<MTLSamplerState> app = [dev newSamplerStateWithDescriptor:sd];
    void *appH = ((nvk_sampler *)ivar(app, "_s"))->s;
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    __weak id wA = nil, wAv = nil, wAf = nil;
    __weak id<MTLCommandBuffer> wcb = nil;
    unsigned fastA = 0, keptB = 0;
    @autoreleasepool {
        id A = db_pipeline(create_rt, target), B = db_pipeline(create_rt, target);
        stage_blobs(A, samp_container(BSN_STAGE_VERTEX, 1, 2), samp_container(BSN_STAGE_FRAGMENT, 1, 0));
        stage_blobs(B, samp_container(BSN_STAGE_VERTEX, 1, 1), samp_container(BSN_STAGE_FRAGMENT, 0, 0));
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        const nvk_cmdbuf *c = ivar(cb, "_c");
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setVertexBuffer:verts offset:0 atIndex:1];
        [enc setFragmentTexture:tex atIndex:0];
        for (int d = 0; d < 3; d++) {   // the first draw takes the list path, the others the C arrays
            [enc setRenderPipelineState:A];
            [enc setFragmentSamplerState:app atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            void *v = static_handle(A, 0), *f = static_handle(A, 1);
            fastA += v && f && f != appH && samp_slot(c, 1, 0) == f && samp_slot(c, 0, 2) == v;
        }
        const uint8_t *none = ivar(A, "_embNone"), *ns = ivar(A, "_embNS");
        CHECK(fastA == 3 && !none[0] && !none[1] && ns[0] == 1 && ns[1] == 1);
        NSArray *__unsafe_unretained *lists = (NSArray *__unsafe_unretained *)ivar(A, "_embSamp");
        wA = A; wAv = lists[0][0][1]; wAf = lists[1][0][1];
        A = nil;   // the test's last reference: the encoder still binds A until the next pipeline
        for (int d = 0; d < 2; d++) {
            [enc setRenderPipelineState:B];
            [enc setFragmentSamplerState:app atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            keptB += samp_slot(c, 1, 0) == appH && samp_slot(c, 0, 1) == static_handle(B, 0);
        }
        const uint8_t *noneB = ivar(B, "_embNone"), *nsB = ivar(B, "_embNS");
        CHECK(keptB == 2 && !noneB[0] && noneB[1] && nsB[0] == 1 && nsB[1] == 0);
        CHECK(wA && wAv && wAf);   // encoding: held by the command buffer's resource set only
        [enc endEncoding]; enc = nil;
        // Committed: the execution worker lets the resource set go as soon as the GPU work ends (nvmtlFinishExecution),
        // which over the no-op DRM shim can be before this thread's next statement, so nothing is read in between.
        [cb commit];
        [cb waitUntilCompleted];
        wcb = cb; cb = nil;
    }
    for (int i = 0; i < 200 && (wcb || wA); i++) usleep(5000);   // completion handlers let go on the queue's threads
    CHECK(!wcb && !wA);   // the pipeline dies with the last command buffer that drew with it
    printf("{\"case\":\"statics\",\"a_fast_draws\":%u,\"b_draws\":%u,\"a_alive_after_release\":%d}\n", fastA, keptB, wA != nil);
}

// #405 B2: a texture's heap slot is released only after every command buffer that recorded it has completed. The
// app's last reference goes while the recorded buffer is still uncommitted: the slot stays handed out (the command
// buffer holds the texture), and is released and queued only once the buffer has completed and let go of it.
static void case_heap(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    __typeof__(nvmtl_vk_heap_census) *census = dlsym(RTLD_DEFAULT, "nvmtl_vk_heap_census");
    __typeof__(nvmtl_vk_opt) *opt = dlsym(RTLD_DEFAULT, "nvmtl_vk_opt");
    CHECK(create_rt && census && opt); if (!create_rt || !census || !opt) return;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    td.width = td.height = 64; td.usage = MTLTextureUsageShaderRead;
    id ps = db_pipeline(create_rt, target);
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    enum { N = 8 };
    uint32_t h0[3], h1[3], h2[3]; census(h0);
    id<MTLCommandBuffer> cb = nil;
    @autoreleasepool {
        cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:ps];
        [enc setVertexBuffer:verts offset:0 atIndex:1];
        for (int k = 0; k < N; k++) @autoreleasepool {
            id<MTLTexture> t = [dev newTextureWithDescriptor:td];
            [enc setFragmentTexture:t atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }   // the test's references to the N textures are gone
        [enc endEncoding];
    }
    census(h1);
    const int held = h1[0] == h0[0] + N && h1[1] == h0[1];
    CHECK(held);   // every slot is still handed out: the uncommitted buffer holds its textures
    [cb commit]; [cb waitUntilCompleted];
    int released = 0;
    for (int w = 0; w < 1000 && !released; w++) {   // the completion path lets go of the resources after the waiter wakes
        census(h2); released = h2[0] == h0[0] && h2[1] == h0[1] + N;
        if (!released) usleep(1000);
    }
    CHECK(released);
    printf("{\"case\":\"heap\",\"opt\":\"0x%x\",\"textures\":%d,\"live_before\":%u,\"live_recorded\":%u,\"live_completed\":%u,"
           "\"queued_before\":%u,\"queued_completed\":%u,\"next_slot\":%u,\"held\":%d,\"released\":%d}\n",
           opt(), N, h0[0], h1[0], h2[0], h0[1], h2[1], h2[2], held, released);
    cb = nil;
}

// #441: a bi-planar IOSurface (NV12 '420v', P010 'x420') sampled as Metal samples it, a texture per plane (R8 / RG8,
// R16 / RG16), over FRAMES frames that each change the surface on the CPU (a new seed). A plane the plugin imports maps
// the surface's own pages: no surface-in upload per frame. A plane it cannot import (a row pitch that is not a multiple
// of 32 bytes, an offset that is not a multiple of the element size) is a private image uploaded once per frame.
typedef struct { const char *name; uint32_t fourcc, bpe0, w, h, row0, row1, off0, off1; int imported; } plane_case;
static IOSurfaceRef planar_surface(const plane_case *c) {
    const uint32_t h1 = c->h / 2, size0 = c->row0 * c->h, size1 = c->row1 * h1;
    NSArray *planes = @[
        @{ (id)kIOSurfacePlaneWidth: @(c->w), (id)kIOSurfacePlaneHeight: @(c->h), (id)kIOSurfacePlaneBytesPerElement: @(c->bpe0),
           (id)kIOSurfacePlaneBytesPerRow: @(c->row0), (id)kIOSurfacePlaneOffset: @(c->off0), (id)kIOSurfacePlaneSize: @(size0) },
        @{ (id)kIOSurfacePlaneWidth: @(c->w / 2), (id)kIOSurfacePlaneHeight: @(h1), (id)kIOSurfacePlaneBytesPerElement: @(2 * c->bpe0),
           (id)kIOSurfacePlaneBytesPerRow: @(c->row1), (id)kIOSurfacePlaneOffset: @(c->off1), (id)kIOSurfacePlaneSize: @(size1) } ];
    const uint32_t end = c->off1 + size1;
    return IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @(c->w), (id)kIOSurfaceHeight: @(c->h),
        (id)kIOSurfacePixelFormat: @(c->fourcc), (id)kIOSurfacePlaneInfo: planes, (id)kIOSurfaceAllocSize: @((end + 4095u) & ~4095u) });
}
static void case_planes(void) {
    void (*counts)(unsigned long long[7]) = dlsym(RTLD_DEFAULT, "nvmtl_surface_counts");
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    CHECK(counts && create_rt); if (!counts || !create_rt) return;
    enum { FRAMES = 16 };
    // page-aligned planes (the decoder's pool with kCVPixelBufferPlaneAlignmentKey 4096), CoreVideo's default layout
    // (plane 0 at +64, 64-byte rows), a row pitch off the 32-byte unit, a chroma plane at an odd offset
    const plane_case cases[] = {
        { "nv12-page", 0x34323076 /* '420v' */, 1, 256, 128, 256, 256, 0, 32768, 1 },
        { "p010-page", 0x78343230 /* 'x420' */, 2, 256, 128, 512, 512, 0, 65536, 1 },
        { "nv12-cv",   0x34323076, 1, 256, 128, 256, 256, 64, 64 + 32768, 1 },
        { "p010-cv",   0x78343230, 2, 256, 128, 512, 512, 64, 64 + 65536, 1 },
        { "nv12-pitch", 0x34323076, 1, 256, 128, 272, 272, 0, 36864, 0 },
        { "nv12-odd",  0x34323076, 1, 256, 128, 256, 256, 0, 32769, -1 },
    };
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    id ps = db_pipeline(create_rt, target);
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    for (unsigned k = 0; k < sizeof cases / sizeof cases[0]; k++) @autoreleasepool {
        const plane_case *c = &cases[k];
        IOSurfaceRef s = planar_surface(c);
        CHECK(s && IOSurfaceGetPlaneCount(s) == 2); if (!s) continue;
        const size_t got_off1 = (size_t)((uint8_t *)IOSurfaceGetBaseAddressOfPlane(s, 1) - (uint8_t *)IOSurfaceGetBaseAddress(s));
        const MTLPixelFormat f0 = c->bpe0 == 2 ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm, f1 = c->bpe0 == 2 ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm;
        MTLTextureDescriptor *pd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f0 width:c->w height:c->h mipmapped:NO];
        pd.usage = MTLTextureUsageShaderRead;
        unsigned long long n0[7], n1[7], n2[7]; counts(n0);
        id<MTLTexture> luma = [dev newTextureWithDescriptor:pd iosurface:s plane:0];
        pd.pixelFormat = f1; pd.width = c->w / 2; pd.height = c->h / 2;
        id<MTLTexture> chroma = [dev newTextureWithDescriptor:pd iosurface:s plane:1];
        CHECK(luma && chroma); if (!luma || !chroma) { CFRelease(s); continue; }
        counts(n1);
        const int mapped0 = *(BOOL *)ivar(luma, "_hostOn"), mapped1 = *(BOOL *)ivar(chroma, "_hostOn");
        for (int fr = 0; fr < FRAMES; fr++) {
            IOSurfaceLock(s, 0, NULL);
            ((uint8_t *)IOSurfaceGetBaseAddressOfPlane(s, 0))[0] = (uint8_t)fr; ((uint8_t *)IOSurfaceGetBaseAddressOfPlane(s, 1))[0] = (uint8_t)fr;
            IOSurfaceUnlock(s, 0, NULL);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:ps];
            [enc setVertexBuffer:verts offset:0 atIndex:1];
            [enc setFragmentTexture:luma atIndex:0];
            [enc setFragmentTexture:chroma atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
        }
        counts(n2);
        const unsigned long long copies = n2[4] - n1[4], planes = n1[2] - n0[2], priv = n1[3] - n0[3];
        // imported 1: both planes map the pages, 0 copies; 0: neither (the pitch), 2 copies a frame; -1: the luma plane
        // maps, the odd chroma offset is refused unless ANV takes a 1-byte aligned RG8 bind (then both map)
        const int both = mapped0 && mapped1 && planes == 2 && priv == 0 && copies == 0;
        const int neither = !mapped0 && !mapped1 && planes == 0 && priv == 2 && copies == 2 * FRAMES;
        const int luma_only = mapped0 && !mapped1 && planes == 1 && priv == 1 && copies == FRAMES;
        if (c->imported == 1) CHECK(both);
        else if (c->imported == 0) CHECK(neither);
        else CHECK(luma_only || both);
        printf("{\"case\":\"planes\",\"surface\":\"%s\",\"plane1_offset\":%zu,\"mapped\":[%d,%d],\"plane_imports\":%llu,"
               "\"private\":%llu,\"frames\":%d,\"copies_per_frame\":%.2f}\n", c->name, got_off1, mapped0, mapped1, planes, priv,
               FRAMES, (double)copies / FRAMES);
        luma = chroma = nil;
        CFRelease(s);
    }
}

static void case_draw(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    __typeof__(nvmtl_vk_opt) *opt = dlsym(RTLD_DEFAULT, "nvmtl_vk_opt");
    CHECK(create_rt && opt); if (!create_rt || !opt) return;
    const int CBS = env_int("CBS", 200), DRAWS = env_int("DRAWS", 46);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    td.width = td.height = 64; td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex[4]; for (int k = 0; k < 4; k++) tex[k] = [dev newTextureWithDescriptor:td];
    id ps = db_pipeline(create_rt, target);
    id<MTLBuffer> stream = [dev newBufferWithLength:1 << 16 options:MTLResourceStorageModeShared];
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    Method add = class_getInstanceMethod(NSClassFromString(@"BigSurfMTLResSet"), @selector(addObject:));
    g_add_imp = (void (*)(id, SEL, id))method_setImplementation(add, (IMP)counted_add);
    // per command buffer one encoder of DRAWS draws, committed and waited for, so its sets retire into the next
    uint64_t ns = 0, k[7] = { 0 }; unsigned long na = 0, nd = 0, skipped = 0, bound = 0;
    g_counted = pthread_self();
    for (int e = 0; e < CBS; e++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        const nvk_cmdbuf *c = ivar(cb, "_c");
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:ps];
        [enc setVertexBuffer:verts offset:0 atIndex:1];
        for (int d = 0; d < DRAWS; d++) {
            [enc setVertexBuffer:stream offset:(NSUInteger)d * 256 atIndex:0];
            [enc setFragmentTexture:tex[d & 3] atIndex:0];
            const unsigned long a = allocs(), ad = atomic_load(&g_adds);
            struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC_RAW, &t0);
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            clock_gettime(CLOCK_MONOTONIC_RAW, &t1);
            if (e) { ns += (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000ull + (uint64_t)t1.tv_nsec - (uint64_t)t0.tv_nsec;   // the first buffer warms up
                     na += allocs() - a; nd += atomic_load(&g_adds) - ad; }
        }
        [enc endEncoding];
        if (e) { k[0] += c->set_taken; k[1] += c->set_writes; k[2] += c->set_copies; k[3] += c->slot_visits; k[4] += c->bind_calls;
                 k[5] += c->bind_skips; k[6] += c->table_bytes; }
        skipped += c->skipped; bound += c->bind_calls + c->bind_skips;
        [cb commit]; [cb waitUntilCompleted];
    }
    g_counted = (pthread_t)0;
    const double draws = (double)(CBS - 1) * DRAWS;
    printf("{\"case\":\"draw\",\"opt\":\"0x%x\",\"draws\":%.0f,\"ns_per_draw\":%.0f,\"allocs_per_draw\":%.3f,"
           "\"adds_per_draw\":%.3f,\"sets_per_draw\":%.3f,\"writes_per_draw\":%.3f,\"copies_per_draw\":%.3f,\"visits_per_set\":%.1f,"
           "\"binds_per_draw\":%.3f,\"binds_left_out_per_draw\":%.3f,\"table_bytes_per_draw\":%.0f,\"skipped\":%lu}\n",
           opt(), draws, (double)ns / draws, na / draws, nd / draws, k[0] / draws, k[1] / draws, k[2] / draws,
           k[0] ? (double)k[3] / (double)k[0] : 0.0, k[4] / draws, k[5] / draws, (double)k[6] / draws, skipped);
    CHECK(!skipped && bound == (unsigned long)CBS * DRAWS);
    const char *md = getenv("MAX_ADDS");
    if (md) CHECK(nd / draws <= atof(md));
}

// #334: the plugin's per-draw re-checks (trace request, capture selection, G17 switch) read a clock several times per
// draw. CLOCK_MONOTONIC_RAW is mach_continuous_time (4 % of the plugin's WindowServer samples in run I's space switch);
// in a process no capture selects, a draw and the fragment texture bind before it read it 0 times (#1045: the bind's
// dump-request re-check read it once per bind). Counted through an interpose of clock_gettime_nsec_np on the encoding
// thread (tests/ClockCount.c, inserted after the shim), over the draw case's workload.
static void case_clock(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    void (*count_on)(pthread_t) = dlsym(RTLD_DEFAULT, "clockcount_thread");
    unsigned long (*count)(void) = dlsym(RTLD_DEFAULT, "clockcount_reads");
    CHECK(create_rt && count_on && count); if (!create_rt || !count_on || !count) return;
    const int CBS = env_int("CBS", 20), DRAWS = env_int("DRAWS", 46);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    td.width = td.height = 64; td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex[4]; for (int k = 0; k < 4; k++) tex[k] = [dev newTextureWithDescriptor:td];
    id ps = db_pipeline(create_rt, target);
    id<MTLBuffer> stream = [dev newBufferWithLength:1 << 16 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    unsigned long reads = 0;
    count_on(pthread_self());
    for (int e = 0; e < CBS; e++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:ps];
        for (int d = 0; d < DRAWS; d++) {
            [enc setVertexBuffer:stream offset:(NSUInteger)d * 256 atIndex:0];
            const unsigned long r0 = count();
            [enc setFragmentTexture:tex[d & 3] atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            if (e) reads += count() - r0;
        }
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
    }
    count_on((pthread_t)0);
    const double draws = (double)(CBS - 1) * DRAWS;
    printf("{\"case\":\"clock\",\"draws\":%.0f,\"monotonic_raw_reads_per_draw\":%.3f}\n", draws, reads / draws);
    CHECK(reads == 0);
}

// #1045: the feedback-loop barrier of a pass that samples its own target (RenderBox's coverage and filter passes) is
// recorded before a draw only while a fragment slot is bound to the target. One pass: the target bound to slot 0 and
// one draw (1 barrier); slot 0 rebound to another texture and DRAWS draws (none); slot 0 set to nil and one draw
// (none); the target bound to slot 1 and one draw (1 barrier). Read from the command buffer's feedback_barriers.
static void case_feedback(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    CHECK(create_rt); if (!create_rt) return;
    const int DRAWS = env_int("DRAWS", 12);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    td.width = td.height = 64; td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> plain = [dev newTextureWithDescriptor:td];
    id ps = db_pipeline(create_rt, target);
    id<MTLBuffer> stream = [dev newBufferWithLength:1 << 16 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    const nvk_cmdbuf *c = ivar(cb, "_c");
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:ps];
    [enc setVertexBuffer:stream offset:0 atIndex:0];
    [enc setFragmentTexture:target atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    const unsigned aliased = c->feedback_barriers;
    [enc setFragmentTexture:plain atIndex:0];
    for (int d = 0; d < DRAWS; d++) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    const unsigned rebound = c->feedback_barriers;
    [enc setFragmentTexture:nil atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    const unsigned unbound = c->feedback_barriers;
    [enc setFragmentTexture:target atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    const unsigned again = c->feedback_barriers;
    [enc endEncoding];
    const unsigned long skipped = c->skipped;
    [cb commit]; [cb waitUntilCompleted];
    printf("{\"case\":\"feedback\",\"draws\":%d,\"barriers_after_aliased_draw\":%u,\"after_rebind_draws\":%u,"
           "\"after_nil_draw\":%u,\"after_second_alias\":%u,\"skipped\":%lu}\n", DRAWS + 3, aliased, rebound, unbound, again, skipped);
    CHECK(!skipped && cb.status == MTLCommandBufferStatusCompleted);
    CHECK(aliased == 1); CHECK(rebound == 1); CHECK(unbound == 1); CHECK(again == 2);
}

// #1045: on ANV over xe a command buffer is complete when its fence wait succeeds, so the plugin records no completion
// witness (a barrier pair and a 4-byte fill per command buffer, read back at completion) and reuses the buffer's
// command pool on the fence alone. Run with pool reuse on, the default (main drops this file's usual
// NVMTL_NO_POOL_REUSE): the noop shim completes an exec without running the batch, so a recorded witness never lands
// and its buffer ends in an error after the witness wait. Every buffer here completes without one.
static void case_fencekeep(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    CHECK(create_rt); if (!create_rt) return;
    const int CBS = env_int("CBS", 4);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    id ps = db_pipeline(create_rt, target);
    id<MTLBuffer> stream = [dev newBufferWithLength:1 << 16 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    int completed = 0, errors = 0;
    for (int e = 0; e < CBS; e++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:ps];
        [enc setVertexBuffer:stream offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        completed += cb.status == MTLCommandBufferStatusCompleted; errors += cb.error != nil;
    }
    printf("{\"case\":\"fencekeep\",\"buffers\":%d,\"completed\":%d,\"errors\":%d}\n", CBS, completed, errors);
    CHECK(completed == CBS && !errors);
}

// #1045: commits from several threads on two queues. Each thread's commit submits its buffer on that thread under the
// submit gate while the execution worker advances and other threads commit; a buffer that is enqueued first and
// committed after later buffers holds its queue's order. Every buffer completes, and each queue's completed handlers
// run in the order of its reservations (enqueue, or commit when not enqueued), which the test records under its own
// lock around the reserving call.
static void case_threads(void) {
    enum { THREADS = 4 };
    const int CBS = env_int("CBS", 60);
    IOSurfaceRef surf[THREADS]; NSMutableArray<id<MTLTexture>> *tex = [NSMutableArray new];
    for (int t = 0; t < THREADS; t++) { surf[t] = surface(64, 64); [tex addObject:surface_texture(surf[t], 64, 64)]; }
    NSLock *order = [NSLock new];
    static unsigned long reserved[2], done[2], out_of_order, completed;   // under `order`
    dispatch_group_t g = dispatch_group_create();
    for (int t = 0; t < THREADS; t++) {
        dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            const int qi = t & 1;
            id<MTLCommandQueue> q = qi ? other : queue;
            for (int e = 0; e < CBS; e++) @autoreleasepool {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:load_pass(tex[t])];
                [enc setFragmentTexture:tex[(t + 1) % THREADS] atIndex:0];
                [enc endEncoding];
                const BOOL early = (e % 7) == 3;   // reserves its place now, commits after a pause
                [order lock];
                const unsigned long mine = reserved[qi]++;
                [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
                    [order lock];
                    if (mine != done[qi]) out_of_order++;
                    done[qi] = mine + 1;
                    completed += b.status == MTLCommandBufferStatusCompleted;
                    [order unlock];
                }];
                if (early) [cb enqueue]; else [cb commit];
                [order unlock];
                if (early) { usleep(200); [cb commit]; }
                if ((e & 15) == 15) [cb waitUntilCompleted];
            }
        });
    }
    const long timed_out = dispatch_group_wait(g, dispatch_time(DISPATCH_TIME_NOW, 60ll * NSEC_PER_SEC));
    id<MTLCommandBuffer> last[2] = { [queue commandBuffer], [other commandBuffer] };
    if (!timed_out) for (int k = 0; k < 2; k++) { [last[k] commit]; [last[k] waitUntilCompleted]; }
    usleep(200000);   // the completed handlers are dispatched after the wait returns
    [order lock];
    printf("{\"case\":\"threads\",\"threads\":%d,\"buffers\":%d,\"completed\":%lu,\"out_of_order\":%lu,\"timed_out\":%d}\n",
           THREADS, THREADS * CBS, completed, out_of_order, timed_out != 0);
    CHECK(!timed_out); CHECK(completed == (unsigned long)THREADS * CBS); CHECK(out_of_order == 0);
    [order unlock];
    for (int t = 0; t < THREADS; t++) CFRelease(surf[t]);
}

// #1045: the command-buffer class lock on the frame path. (1) A bind of a host-aliased IOSurface texture (the image is
// the surface's own pages, as every WindowServer surface is) imports nothing, so it does not take the class lock for
// the pending-write lookup: 0 entries on the encoding thread over BINDS binds, with another queue's surface write
// committed first so the lookup table is not empty. (2) A commit submits its parts (submit at commit, and the
// worker's ahead pass) without the class lock: no DRM_IOCTL_XE_EXEC is made by a thread that holds it. Counted by
// tests/LockCount.c, inserted after the shim.
static void case_locks(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    void (*monitor)(void *) = dlsym(RTLD_DEFAULT, "lockcount_monitor");
    void (*count_on)(pthread_t) = dlsym(RTLD_DEFAULT, "lockcount_thread");
    unsigned long (*enters)(void) = dlsym(RTLD_DEFAULT, "lockcount_enters");
    unsigned long (*exec)(void) = dlsym(RTLD_DEFAULT, "lockcount_exec");
    unsigned long (*exec_held)(void) = dlsym(RTLD_DEFAULT, "lockcount_exec_held");
    CHECK(create_rt && monitor && count_on && enters && exec && exec_held);
    if (!create_rt || !monitor || !count_on || !enters || !exec || !exec_held) return;
    enum { W = 256, H = 128 };
    const int CBS = env_int("CBS", 6), BINDS = env_int("BINDS", 32);
    IOSurfaceRef ts = surface(W, H), ss = surface(64, 64), os = surface(64, 64);
    id<MTLTexture> target = surface_texture(ts, W, H), src = surface_texture(ss, 64, 64), written = surface_texture(os, 64, 64);
    const int mapped = *(BOOL *)ivar(target, "_hostOn") && *(BOOL *)ivar(src, "_hostOn");
    CHECK(mapped);
    id ps = db_pipeline(create_rt, target);
    id<MTLBuffer> stream = [dev newBufferWithLength:1 << 16 options:MTLResourceStorageModeShared];
    monitor((__bridge void *)NSClassFromString(@"BigSurfMTLCommandBuffer"));
    unsigned long bind_enters = 0;
    for (int e = 0; e < CBS; e++) {
        // another queue's committed write of a surface: the pending-write table has an entry while this buffer encodes
        id<MTLCommandBuffer> first = [other commandBuffer];
        [[first renderCommandEncoderWithDescriptor:load_pass(written)] endEncoding];
        [first commit];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:load_pass(target)];
        [enc setRenderPipelineState:ps];
        [enc setVertexBuffer:stream offset:0 atIndex:0];
        count_on(pthread_self());
        const unsigned long n0 = enters();
        for (int b = 0; b < BINDS; b++) [enc setFragmentTexture:src atIndex:0];
        bind_enters += enters() - n0;
        count_on((pthread_t)0);
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted]; [first waitUntilCompleted];
    }
    // (3) A render pass whose target size and format the process has already logged takes no process-wide monitor
    // for the two first-use logs (@synchronized([NSObject class]), shared with the capture and dump paths).
    monitor((__bridge void *)[NSObject class]);
    unsigned long pass_enters = 0;
    const int PASSES = env_int("PASSES", 16);
    id<MTLCommandBuffer> pcb = [queue commandBuffer];
    for (int k = 0; k <= PASSES; k++) {
        if (k) count_on(pthread_self());   // the first pass logs
        const unsigned long n0 = enters();
        id<MTLRenderCommandEncoder> enc = [pcb renderCommandEncoderWithDescriptor:load_pass(target)];
        pass_enters += enters() - n0;
        count_on((pthread_t)0);
        [enc endEncoding];
    }
    [pcb commit]; [pcb waitUntilCompleted];
    printf("{\"case\":\"locks\",\"host_alias\":%d,\"binds\":%d,\"class_lock_entries_in_binds\":%lu,"
           "\"exec_ioctls\":%lu,\"exec_ioctls_under_class_lock\":%lu,\"passes\":%d,\"process_monitor_entries_in_pass_begin\":%lu}\n",
           mapped, CBS * BINDS, bind_enters, exec(), exec_held(), PASSES, pass_enters);
    CHECK(bind_enters == 0);
    CHECK(exec() >= (unsigned long)CBS);   // the count sees the submits
    CHECK(exec_held() == 0);
    CHECK(pass_enters == 0);
    CFRelease(ts); CFRelease(ss); CFRelease(os);
}

// #676: a surface this process maps read-only (WindowServer's mapping of another process's window, a decoded frame)
// cannot be bound writable: xe refuses it (EPERM). Its pages are imported and bound read-only when every wrapper only
// samples: 0 copies per frame, and a blit or replaceRegion into it is dropped. A wrapper that renders into it takes a
// private image, uploaded once, whose CPU publish into the read-only pages is dropped. The same surface left writable imports writable, as before. vm_protect stands in for the mapping.
static void ro_frames(id ps, MTLRenderPassDescriptor *rp, id<MTLBuffer> verts, id<MTLTexture> a, id<MTLTexture> b, int frames) {
    for (int fr = 0; fr < frames; fr++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:ps]; [enc setVertexBuffer:verts offset:0 atIndex:1];
        [enc setFragmentTexture:a atIndex:0]; if (b) [enc setFragmentTexture:b atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
    }
}
static int ro_protect(IOSurfaceRef s, vm_prot_t prot) {
    const size_t pg = (size_t)getpagesize(), len = (IOSurfaceGetAllocSize(s) + pg - 1) & ~(pg - 1);
    return vm_protect(mach_task_self(), (vm_address_t)IOSurfaceGetBaseAddress(s), len, FALSE, prot) == KERN_SUCCESS;
}
static void case_readonly(void) {
    void (*counts)(unsigned long long[7]) = dlsym(RTLD_DEFAULT, "nvmtl_surface_counts");
    void (*imports)(uint64_t[2]) = dlsym(RTLD_DEFAULT, "nvmtl_vk_host_import_counts");
    unsigned long long (*drops)(void) = dlsym(RTLD_DEFAULT, "nvmtl_ro_write_drops");
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    CHECK(counts && imports && drops && create_rt); if (!counts || !imports || !drops || !create_rt) return;
    enum { FRAMES = 16, W = 256, H = 128 };
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    id ps = db_pipeline(create_rt, target);
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLBuffer> src = [dev newBufferWithLength:W * 4 * H options:MTLResourceStorageModeShared];
    // ro: 0 writable, 1 read-only; usage: the wrapper's
    const struct { const char *name; int ro; MTLTextureUsage usage; } cases[] = {
        { "bgra-writable", 0, MTLTextureUsageShaderRead },
        { "bgra-ro", 1, MTLTextureUsageShaderRead },
        { "bgra-ro-render", 1, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget },
    };
    for (unsigned k = 0; k < sizeof cases / sizeof cases[0]; k++) @autoreleasepool {
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H),
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(W * 4), (id)kIOSurfacePixelFormat: @(0x42475241u /* 'BGRA' */) });
        CHECK(s); if (!s) continue;
        IOSurfaceLock(s, 0, NULL); memset(IOSurfaceGetBaseAddress(s), 0x5a, IOSurfaceGetAllocSize(s)); IOSurfaceUnlock(s, 0, NULL);
        if (cases[k].ro) CHECK(ro_protect(s, VM_PROT_READ));
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        sd.usage = cases[k].usage;
        unsigned long long n0[7], n1[7], n2[7]; uint64_t i0[2], i1[2]; counts(n0); imports(i0);
        id<MTLTexture> t = [dev newTextureWithDescriptor:sd iosurface:s plane:0];
        CHECK(t); if (!t) { ro_protect(s, VM_PROT_READ | VM_PROT_WRITE); CFRelease(s); continue; }
        counts(n1); imports(i1);
        const int mapped = *(BOOL *)ivar(t, "_hostOn"), ro = *(BOOL *)ivar(t, "_hostRO");
        ro_frames(ps, rp, verts, t, nil, FRAMES);
        const unsigned long long d0 = drops();
        id<MTLCommandBuffer> cb = [queue commandBuffer];   // a blit into the surface
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:W * 4 sourceBytesPerImage:W * 4 * H sourceSize:MTLSizeMake(W, H, 1)
                 toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        const unsigned long long dropped = drops() - d0;
        counts(n2);
        const unsigned long long copies = n2[4] - n1[4], ro_imports = n1[5] - n0[5], refused = n1[6] - n0[6], priv = n1[3] - n0[3];
        const uint64_t bound_rw = i1[0] - i0[0], bound_ro = i1[1] - i0[1];
        if (!cases[k].ro) CHECK(mapped && !ro && ro_imports == 0 && bound_rw == 1 && bound_ro == 0 && copies == 0 && dropped == 0);
        else if (!(cases[k].usage & MTLTextureUsageRenderTarget))
            CHECK(mapped && ro && ro_imports == 1 && refused == 0 && bound_ro == 1 && bound_rw == 0 && copies == 0 && dropped == 1);
        else CHECK(!mapped && !ro && refused == 1 && priv == 1 && bound_ro == 1 && dropped == 1);   // the blit lands; its CPU publish is dropped
        printf("{\"case\":\"readonly\",\"surface\":\"%s\",\"mapped\":%d,\"read_only\":%d,\"bound_writable\":%llu,"
               "\"bound_read_only\":%llu,\"ro_refused\":%llu,\"private\":%llu,\"frames\":%d,\"copies_per_frame\":%.2f,"
               "\"blits_dropped\":%llu}\n", cases[k].name, mapped, ro, (unsigned long long)bound_rw, (unsigned long long)bound_ro,
               refused, priv, FRAMES, (double)copies / FRAMES, dropped);
        t = nil;
        if (cases[k].ro) CHECK(ro_protect(s, VM_PROT_READ | VM_PROT_WRITE));
        CFRelease(s);
    }
    // a decoded NV12 frame mapped read-only: both planes import read-only
    const plane_case nv = { "nv12-ro", 0x34323076, 1, 256, 128, 256, 256, 0, 32768, 1 };
    IOSurfaceRef s = planar_surface(&nv);
    CHECK(s && ro_protect(s, VM_PROT_READ)); if (!s) return;
    MTLTextureDescriptor *pd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:256 height:128 mipmapped:NO];
    pd.usage = MTLTextureUsageShaderRead;
    unsigned long long n0[7], n1[7], n2[7]; counts(n0);
    id<MTLTexture> luma = [dev newTextureWithDescriptor:pd iosurface:s plane:0];
    pd.pixelFormat = MTLPixelFormatRG8Unorm; pd.width = 128; pd.height = 64;
    id<MTLTexture> chroma = [dev newTextureWithDescriptor:pd iosurface:s plane:1];
    CHECK(luma && chroma);
    counts(n1);
    if (luma && chroma) ro_frames(ps, rp, verts, luma, chroma, FRAMES);
    counts(n2);
    const int both = luma && chroma && *(BOOL *)ivar(luma, "_hostRO") && *(BOOL *)ivar(chroma, "_hostRO");
    CHECK(both && n1[5] - n0[5] == 2 && n1[2] - n0[2] == 2 && n2[4] - n1[4] == 0);
    printf("{\"case\":\"readonly\",\"surface\":\"nv12-ro\",\"read_only_planes\":%llu,\"frames\":%d,\"copies_per_frame\":%.2f}\n",
           n1[5] - n0[5], FRAMES, (double)(n2[4] - n1[4]) / FRAMES);
    luma = chroma = nil;
    CHECK(ro_protect(s, VM_PROT_READ | VM_PROT_WRITE));
    CFRelease(s);
}

// #676: the kernel's EPERM for a writable userptr bind (the memory turned read-only after the plugin looked at it) is
// a refusal, not a lost device. The shim refuses the next writable userptr bind once (BSXE_XE_SHIM_USERPTR_EPERM_ONCE,
// test only); ANV maps it to VK_ERROR_INVALID_EXTERNAL_HANDLE and gives its bind-timeline point back, so the wrapper
// falls back to a private image with an upload, later work on the device completes, and the next import maps again.
static void case_eperm(void) {
    void (*counts)(unsigned long long[7]) = dlsym(RTLD_DEFAULT, "nvmtl_surface_counts");
    void (*imports)(uint64_t[2]) = dlsym(RTLD_DEFAULT, "nvmtl_vk_host_import_counts");
    void (*shim)(unsigned long long[2]) = dlsym(RTLD_DEFAULT, "xe_shim_userptr_counts");
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    CHECK(counts && imports && shim && create_rt); if (!counts || !imports || !shim || !create_rt) return;
    enum { FRAMES = 4, W = 256, H = 128 };
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    id ps = db_pipeline(create_rt, target);
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    // pass 0: the bind is refused; pass 1: the same kind of import with nothing refused
    for (int pass = 0; pass < 2; pass++) @autoreleasepool {
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H),
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(W * 4), (id)kIOSurfacePixelFormat: @(0x42475241u) });
        CHECK(s); if (!s) continue;
        IOSurfaceLock(s, 0, NULL); memset(IOSurfaceGetBaseAddress(s), 0x5a, IOSurfaceGetAllocSize(s)); IOSurfaceUnlock(s, 0, NULL);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        sd.usage = MTLTextureUsageShaderRead;
        unsigned long long n0[7], n1[7], n2[7], s0[2], s1[2]; uint64_t i0[2], i1[2];
        counts(n0); imports(i0); shim(s0);
        if (pass == 0) setenv("BSXE_XE_SHIM_USERPTR_EPERM_ONCE", "1", 1);
        id<MTLTexture> t = [dev newTextureWithDescriptor:sd iosurface:s plane:0];
        CHECK(t); if (!t) { CFRelease(s); continue; }
        counts(n1); imports(i1); shim(s1);
        const int mapped = *(BOOL *)ivar(t, "_hostOn");
        int completed = 1;
        for (int fr = 0; fr < FRAMES; fr++) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:ps]; [enc setVertexBuffer:verts offset:0 atIndex:1];
            [enc setFragmentTexture:t atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) completed = 0;
        }
        counts(n2);
        const unsigned long long refused = s1[1] - s0[1], priv = n1[3] - n0[3], copies = n2[4] - n1[4];
        const uint64_t bound_rw = i1[0] - i0[0];
        if (pass == 0) CHECK(refused == 1 && !mapped && priv == 1 && bound_rw == 0 && n1[1] == n0[1] && copies >= 1 && completed);
        else CHECK(refused == 0 && mapped && priv == 0 && bound_rw == 1 && copies == 0 && completed);
        printf("{\"case\":\"eperm\",\"pass\":%d,\"shim_eperm\":%llu,\"mapped\":%d,\"private\":%llu,\"bound_writable\":%llu,"
               "\"uploads\":%llu,\"frames_completed\":%d}\n", pass, refused, mapped, priv, (unsigned long long)bound_rw, copies, completed);
        t = nil;
        CFRelease(s);
    }
    // the one-shot switch was used up
    CHECK(!getenv("BSXE_XE_SHIM_USERPTR_EPERM_ONCE"));
}

// #334: BigSurfEncode's plugin counters (draw_ns, pass_ns, begin_ns, bind_ns) cover the plugin's own calls. A
// space-back command buffer as WindowServer encodes it (run G: 85 draws over 22 passes): per pass a render encoder,
// its pipeline (the Vulkan pass begins there), viewport and a vertex buffer; per draw a vertex buffer offset, a
// fragment texture, a sampler and a scissor. The case times every call from outside and compares the sum with the
// counters of the open record (nvmtl_encode_peek), before commit. Fails when the counters leave out more than a
// fifth of the calls' time (pass_ns and draw_ns alone covered 0.62 on the host) or count more than they took.
static uint64_t ticks_ns(uint64_t t) { static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb); return t * tb.numer / tb.denom; }
static void case_attrib(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    void (*peek)(uint64_t[4]) = (void (*)(uint64_t[4]))dlsym(RTLD_DEFAULT, "nvmtl_encode_peek");
    CHECK(create_rt && peek); if (!create_rt || !peek) return;
    const int CBS = env_int("CBS", 20), PASSES = env_int("PASSES", 22), DRAWS = env_int("DRAWS", 4);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:512 height:512 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    enum { NT = 6 };
    id<MTLTexture> targets[NT]; for (int k = 0; k < NT; k++) targets[k] = [dev newTextureWithDescriptor:td];
    td.width = td.height = 64; td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex[4]; for (int k = 0; k < 4; k++) tex[k] = [dev newTextureWithDescriptor:td];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];
    id ps = db_pipeline(create_rt, targets[0]);
    id<MTLBuffer> stream = [dev newBufferWithLength:1 << 16 options:MTLResourceStorageModeShared];
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp[NT];
    for (int k = 0; k < NT; k++) {   // Clear and Load passes, as CoreAnimation's are
        rp[k] = [MTLRenderPassDescriptor renderPassDescriptor];
        rp[k].colorAttachments[0].texture = targets[k];
        rp[k].colorAttachments[0].loadAction = (k & 1) ? MTLLoadActionLoad : MTLLoadActionClear;
        rp[k].colorAttachments[0].storeAction = MTLStoreActionStore;
    }
    uint64_t outside = 0, counted[4] = { 0 };
    for (int e = 0; e < CBS; e++) { @autoreleasepool {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        uint64_t sum = 0, a;
        for (int p = 0; p < PASSES; p++) {
            a = mach_absolute_time(); id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp[p % NT]];
            [enc setRenderPipelineState:ps];
            [enc setViewport:(MTLViewport){ 0, 0, 512, 512, 0, 1 }];
            [enc setVertexBuffer:verts offset:0 atIndex:1]; sum += mach_absolute_time() - a;
            for (int d = 0; d < DRAWS; d++) {
                a = mach_absolute_time();
                [enc setVertexBuffer:stream offset:(NSUInteger)(p * DRAWS + d) * 64 atIndex:0];
                [enc setFragmentTexture:tex[d & 3] atIndex:0];
                [enc setFragmentSamplerState:samp atIndex:0];
                [enc setScissorRect:(MTLScissorRect){ 0, 0, 256, 256 }];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                sum += mach_absolute_time() - a;
            }
            a = mach_absolute_time(); [enc endEncoding]; sum += mach_absolute_time() - a;
        }
        uint64_t c[4]; peek(c);   // the open record: this buffer's calls (the previous commit cleared it)
        if (e) { outside += ticks_ns(sum); for (int i = 0; i < 4; i++) counted[i] += c[i]; }   // the first buffer warms up
        [cb commit]; [cb waitUntilCompleted];
    } }
    const uint64_t in = counted[0] + counted[1] + counted[2] + counted[3];
    const double cover = outside ? (double)in / (double)outside : 0, n = CBS - 1;
    printf("{\"case\":\"attrib\",\"cbs\":%d,\"calls_us\":%.1f,\"draw_us\":%.1f,\"pass_us\":%.1f,\"begin_us\":%.1f,\"bind_us\":%.1f,\"cover\":%.3f}\n",
           CBS - 1, outside / n / 1e3, counted[0] / n / 1e3, counted[1] / n / 1e3, counted[2] / n / 1e3, counted[3] / n / 1e3, cover);
    CHECK(counted[2] > 0 && counted[3] > 0);
    CHECK(cover >= 0.8 && cover <= 1.0);
}

// #416: nvmtl_vk_submit_begin notes where its queue submit (ANV and the exec ioctl) began and, with the split on, the
// submitting thread's CPU time across it; BigSurfTrace events 12 and 11 carry them. The noted tick lies inside the
// call, the CPU time is no more than the call's own and non-zero in at least one of up to 64 calls (the thread clock
// counts whole microseconds, so a no-op exec on the noop shim can read 0); with the split off the CPU time is 0.
static void case_execsplit(void) {
    void (*split)(int) = (void (*)(int))dlsym(RTLD_DEFAULT, "nvmtl_vk_exec_split");
    void (*exec)(const nvmtl_inflight *, uint64_t *, uint64_t *) = (void (*)(const nvmtl_inflight *, uint64_t *, uint64_t *))dlsym(RTLD_DEFAULT, "nvmtl_vk_inflight_exec");
    __typeof__(nvmtl_vk_cmd_begin) *begin = dlsym(RTLD_DEFAULT, "nvmtl_vk_cmd_begin");
    __typeof__(nvmtl_vk_inflight_new) *fnew = dlsym(RTLD_DEFAULT, "nvmtl_vk_inflight_new");
    __typeof__(nvmtl_vk_inflight_free) *ffree = dlsym(RTLD_DEFAULT, "nvmtl_vk_inflight_free");
    __typeof__(nvmtl_vk_submit_begin_at) *submit = dlsym(RTLD_DEFAULT, "nvmtl_vk_submit_begin_at");
    __typeof__(nvmtl_vk_submit_finish) *finish = dlsym(RTLD_DEFAULT, "nvmtl_vk_submit_finish");
    CHECK(split && exec && begin && fnew && ffree && submit && finish);
    if (!split || !exec || !begin || !fnew || !ffree || !submit || !finish) return;
    for (int on = 1; on >= 0; on--) {
      int nonzero = 0, k = 0;
      for (; k < 64 && (k < 8 || (on && !nonzero)); k++) {
        split(on);
        nvk_cmdbuf c; CHECK(!begin(NULL, &c));
        nvmtl_inflight *f = fnew(); CHECK(f != NULL); if (!f) return;
        const uint64_t c0 = NVMTL_CPU_NS(), t0 = mach_absolute_time();
        const int rc = submit(&c, f, "execsplit");
        const uint64_t t1 = mach_absolute_time(), c1 = NVMTL_CPU_NS();
        CHECK(rc == 0);
        uint64_t tick = 0, cpu = 0; exec(f, &tick, &cpu);
        CHECK(tick >= t0 && tick <= t1);
        if (on) { CHECK(cpu <= c1 - c0); nonzero += cpu > 0; } else CHECK(cpu == 0);
        if (!k) printf("{\"case\":\"execsplit\",\"split\":%d,\"call_ns\":%llu,\"exec_from_ns\":%llu,\"exec_cpu_ns\":%llu}\n", on,
                       (unsigned long long)ticks_ns(t1 - t0), (unsigned long long)ticks_ns(tick - t0), (unsigned long long)cpu);
        if (!rc) CHECK(finish(f) == 0);
        ffree(f);
      }
      if (on) { printf("{\"case\":\"execsplit\",\"split\":1,\"calls\":%d,\"nonzero\":%d}\n", k, nonzero); CHECK(nonzero > 0); }
    }
}

// #920 (SM0): in WindowServer (this process names itself so before the bundle loads) every 8th command buffer carries
// the pass timer, and its passes are added to the gpu: counters by target backing and render area, and by fragment
// function, with no BigSurfPass line; a request file armed later marks the buffers for the lines again. 64 buffers of two passes
// each (a private 256x256 image, an IOSurface's 1024x1024 pages): 8 timed, 16 passes, one query pool made and reused.
static void case_sampled(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    __typeof__(nvmtl_vk_pass_stats_take) *take = dlsym(RTLD_DEFAULT, "nvmtl_vk_pass_stats_take");
    __typeof__(nvmtl_vk_pt_name_of) *name_of = dlsym(RTLD_DEFAULT, "nvmtl_vk_pt_name_of");
    const char *req = getenv("NVMTL_PASSTIME_REQUEST"), *logp = getenv("NVMTL_LOG_PATH");
    CHECK(create_rt && take && name_of && req && logp); if (!create_rt || !take || !name_of || !req || !logp) return;
    unlink(req);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> priv = [dev newTextureWithDescriptor:td];
    IOSurfaceRef s = surface(1024, 1024);
    id<MTLTexture> mapped = surface_texture(s, 1024, 1024);
    CHECK(priv && mapped); if (!priv || !mapped) return;
    id ps = db_pipeline(create_rt, priv);
    // the fragment function by name, as a library's function is
    Class F = NSClassFromString(@"BigSurfMTLFunction"), P = NSClassFromString(@"BigSurfMTLRenderPipelineState");
    id ff = object_getIvar(ps, class_getInstanceVariable(P, "_linkedFrag")), vf = object_getIvar(ps, class_getInstanceVariable(P, "_linkedVert"));
    object_setIvar(ff, class_getInstanceVariable(F, "_fname"), @"db_frag_named");
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vf; pd.fragmentFunction = ff;
    object_setIvar(ps, class_getInstanceVariable(P, "_descriptor"), pd);
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    nvmtl_pass_stats before; take(&before);
    void (^frame)(void) = ^{
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int k = 0; k < 2; k++) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = k ? mapped : priv; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:ps];
            [enc setVertexBuffer:verts offset:0 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
    };
    for (int i = 0; i < 64; i++) @autoreleasepool { frame(); }
    nvmtl_pass_stats st; take(&st);
    const uint64_t made = st.pools_made - before.pools_made;
    unsigned fs_slots = 0; for (unsigned i = 0; i < NVMTL_PTS_FS; i++) fs_slots += st.fs[i] != 0;
    const char *nm = fs_slots ? name_of(st.fs[0]) : NULL;
    unsigned lines = 0;
    { FILE *f = fopen(logp, "r"); char l[2048]; while (f && fgets(l, sizeof l, f)) lines += strstr(l, "BigSurfPass ") != NULL; if (f) fclose(f); }
    printf("{\"case\":\"sampled\",\"buffers\":64,\"timed\":%llu,\"passes\":%llu,\"image_small\":%llu,\"mapped_1_4mp\":%llu,"
           "\"mapped_mp\":%.2f,\"fs\":\"%08x\",\"fs_name\":\"%s\",\"fs_passes\":%llu,\"pools_made\":%llu,\"pass_lines\":%u}\n",
           st.buffers, st.passes, st.n[0][3], st.n[1][1], st.px[1][1] / 1e6, st.fs[0], nm ? nm : "-", st.fs_n[0], made, lines);
    CHECK(st.buffers == 8 && st.passes == 16 && st.requested == 0);
    CHECK(st.n[0][3] == 8 && st.n[1][1] == 8 && st.px[1][1] == 8ull * 1024 * 1024);   // 256x256 image, 1024x1024 mapped
    CHECK(fs_slots == 1 && st.fs_n[0] == 16 && nm && !strcmp(nm, "db_frag_named"));
    CHECK(made <= 1);         // budget: one pool, reused by every timed buffer after the first
    CHECK(lines == 0);        // no request: counters only
    // a request armed (the file newer than the last one seen; it is looked at every 250 ms): lines again
    FILE *r = fopen(req, "w"); if (r) fclose(r);
    usleep(300000);
    for (int i = 0; i < 4; i++) @autoreleasepool { frame(); }
    take(&st);
    lines = 0;
    { FILE *f = fopen(logp, "r"); char l[2048]; while (f && fgets(l, sizeof l, f)) lines += strstr(l, "BigSurfPass ") != NULL; if (f) fclose(f); }
    printf("{\"case\":\"sampled\",\"requested_buffers\":4,\"timed\":%llu,\"requested\":%llu,\"unread\":%llu,\"pass_lines\":%u}\n",
           st.buffers, st.requested, st.unread, lines);
    // the noop exec writes no timestamps, so a requested buffer's lines (written from its read timestamps) do not
    // appear here; the buffer is marked for them
    CHECK(st.buffers == 4 && st.requested == 4 && lines == (st.unread ? 0u : 8u));
    unlink(req);
    CFRelease(s);
}

// #923 (SM3): the pass timer's account of the passes that start with Core Animation's fixed_frag_lph_cph in its
// specialization Xh, which the gpu: line reports by render area. The function is known by the names its pipeline's
// fragment function carries. Each of 64 buffers has five passes: four start with it, on 2048x2048, 2048x1024 and
// 1024x1024 surfaces and a 256x256 image, and one 1024x1024 pass starts with another specialization of the same
// function and only then draws with Xh. 8 buffers are timed: 8 passes in each area class with their render area, the
// fifth pass in none. A take starts the account again: passes of a function with another name add nothing, two more
// timed buffers give two passes, not ten.
static id fn_pipeline(__typeof__(nvmtl_vk_pipeline_create_rt) *create_rt, id<MTLTexture> target, int b_frag, NSString *fname, NSString *spec) {
    nvk_rt rt; memset(&rt, 0, sizeof rt);
    rt.ncol = 1; rt.cfmt[0] = ((nvk_image *)ivar(target, "_i"))->fmt;
    rt.blend[0] = (nvk_blend_state){ 1, 1, 7, 0, 1, 7, 0, 0xf };
    nvk_vertex_input vin; memset(&vin, 0, sizeof vin);
    vin.nattr = 1; vin.attr[0].location = 0; vin.attr[0].buffer = 1; vin.attr[0].mtlfmt = 31 /* MTLVertexFormatFloat4 */;
    vin.layout[1].stride = 16; vin.layout[1].step = 1; vin.layout[1].rate = 1;
    const uint32_t *frag = b_frag ? spv_db_b_frag : spv_db_a_frag; const size_t fsize = b_frag ? sizeof spv_db_b_frag : sizeof spv_db_a_frag;
    Class P = NSClassFromString(@"BigSurfMTLRenderPipelineState"), F = NSClassFromString(@"BigSurfMTLFunction");
    id ps = [P new];
    CHECK(!create_rt(spv_db_vert, sizeof spv_db_vert, frag, fsize, &rt, &vin, 1, NULL, ivar(ps, "_p")));
    id vf = [F new], ff = [F new];
    object_setIvar(vf, class_getInstanceVariable(F, "_spirv"), [NSData dataWithBytes:spv_db_vert length:sizeof spv_db_vert]);
    object_setIvar(ff, class_getInstanceVariable(F, "_spirv"), [NSData dataWithBytes:frag length:fsize]);
    object_setIvar(ff, class_getInstanceVariable(F, "_fname"), fname);
    if (spec) object_setIvar(ff, class_getInstanceVariable(F, "_specName"), spec);
    object_setIvar(ps, class_getInstanceVariable(P, "_linkedVert"), vf);
    object_setIvar(ps, class_getInstanceVariable(P, "_linkedFrag"), ff);
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vf; pd.fragmentFunction = ff;
    object_setIvar(ps, class_getInstanceVariable(P, "_descriptor"), pd);
    return ps;
}
static void case_fnpass(void) {
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    __typeof__(nvmtl_vk_pass_stats_take) *take = dlsym(RTLD_DEFAULT, "nvmtl_vk_pass_stats_take");
    const char *req = getenv("NVMTL_PASSTIME_REQUEST");
    CHECK(create_rt && take && req); if (!create_rt || !take || !req) return;
    unlink(req);   // no request: every 8th buffer is timed, no other
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> small = [dev newTextureWithDescriptor:td];
    IOSurfaceRef s4 = surface(2048, 2048), s2 = surface(2048, 1024), s1 = surface(1024, 1024);
    id<MTLTexture> t4 = surface_texture(s4, 2048, 2048), t2 = surface_texture(s2, 2048, 1024), t1 = surface_texture(s1, 1024, 1024);
    CHECK(small && t4 && t2 && t1); if (!small || !t4 || !t2 || !t1) return;
    id xh = fn_pipeline(create_rt, small, 0, @"fixed_frag_lph_cph", @"Xh");
    id img = fn_pipeline(create_rt, small, 1, @"fixed_frag_lph_cph", @"TimgXh_Isrc");   // the same function, another specialization
    id other = fn_pipeline(create_rt, small, 1, @"db_frag_named", nil);
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    void (^pass)(id<MTLCommandBuffer>, id<MTLTexture>, id, id) = ^(id<MTLCommandBuffer> cb, id<MTLTexture> t, id first, id second) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        for (int k = 0; k < 2; k++) {
            id ps = k ? second : first; if (!ps) continue;
            [enc setRenderPipelineState:ps];
            [enc setVertexBuffer:verts offset:0 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding];
    };
    nvmtl_pass_stats before; take(&before);
    for (int i = 0; i < 64; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        pass(cb, t4, xh, nil); pass(cb, t2, xh, nil); pass(cb, t1, xh, nil); pass(cb, small, xh, nil);
        pass(cb, t1, img, xh);   // starts with the other specialization
        [cb commit]; [cb waitUntilCompleted];
    }
    nvmtl_pass_stats st; take(&st);
    uint64_t fn_ns = 0; for (unsigned z = 0; z < NVMTL_PTF_SIZES; z++) fn_ns += st.fn.ns[z];
    printf("{\"case\":\"fnpass\",\"timed\":%llu,\"passes\":%llu,\"unread\":%llu,\"fn_passes\":[%llu,%llu,%llu,%llu],"
           "\"fn_mp\":[%.2f,%.2f,%.2f,%.2f],\"fn_ms\":%.3f,\"gpu_ms\":%.3f,\"span_s\":%.3f}\n", st.buffers, st.passes, st.unread,
           st.fn.n[0], st.fn.n[1], st.fn.n[2], st.fn.n[3], st.fn.px[0] / 1e6, st.fn.px[1] / 1e6, st.fn.px[2] / 1e6, st.fn.px[3] / 1e6,
           fn_ns / 1e6, st.gpu_ns / 1e6, (st.until_ns - st.since_ns) / 1e9);
    CHECK(st.buffers == 8 && st.passes == 40 && st.requested == 0);
    CHECK(st.fn.n[0] == 8 && st.fn.px[0] == 8ull * 2048 * 2048);   // 4 MP+
    CHECK(st.fn.n[1] == 8 && st.fn.px[1] == 8ull * 2048 * 1024);   // 2-4 MP
    CHECK(st.fn.n[2] == 8 && st.fn.px[2] == 8ull * 1024 * 1024);   // 1-2 MP: the pass that starts with the other specialization is not in it
    CHECK(st.fn.n[3] == 8 && st.fn.px[3] == 8ull * 256 * 256);     // under 1 MP
    // GPU time: the function's passes carry their share of the sample's (the noop exec writes no timestamps: none there)
    CHECK(fn_ns <= st.gpu_ns && (st.unread ? fn_ns == 0 : fn_ns > 0));
    CHECK(st.since_ns == before.until_ns && st.until_ns > st.since_ns);   // the sample spans from the take before it to its own
    // the next window: passes of a function with another name, and of the other specialization
    for (int i = 0; i < 64; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        pass(cb, t1, other, nil); pass(cb, t2, img, nil);
        [cb commit]; [cb waitUntilCompleted];
    }
    nvmtl_pass_stats st2; take(&st2);
    uint64_t n2 = 0, px2 = 0; for (unsigned z = 0; z < NVMTL_PTF_SIZES; z++) { n2 += st2.fn.n[z]; px2 += st2.fn.px[z]; }
    CHECK(st2.buffers == 8 && st2.passes == 16 && n2 == 0 && px2 == 0 && st2.since_ns == st.until_ns);
    // and the function again: two timed buffers, counted from zero
    for (int i = 0; i < 16; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        pass(cb, t1, xh, nil); pass(cb, t1, other, nil);
        [cb commit]; [cb waitUntilCompleted];
    }
    nvmtl_pass_stats st3; take(&st3);
    printf("{\"case\":\"fnpass\",\"other_window_fn_passes\":%llu,\"third_window_timed\":%llu,\"third_window_fn_passes\":%llu}\n",
           n2, st3.buffers, st3.fn.n[2]);
    CHECK(st3.buffers == 2 && st3.passes == 4 && st3.fn.n[2] == 2 && st3.fn.px[2] == 2ull * 1024 * 1024);
    CHECK(st3.fn.n[0] == 0 && st3.fn.n[1] == 0 && st3.fn.n[3] == 0);
    CFRelease(s4); CFRelease(s2); CFRelease(s1);
}

// #880: the frame stats' slowest encode. The command buffer that was open longest is recorded with where its time
// went on the creating thread: here 30 ms asleep between two calls (the caller's own time, off the CPU), one texture
// made while it was open (an entry of the textures kind) and one pass with draws. A shorter buffer after it does not
// replace the record, taking it clears it, and a buffer committed on another thread has its open time only.
static void case_slowenc(void) {
    enum { KINDS = 8, EK_TEX = 0 };
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    void (*take)(uint64_t[8 + KINDS]) = (void (*)(uint64_t[8 + KINDS]))dlsym(RTLD_DEFAULT, "nvmtl_slow_encode_take");
    CHECK(create_rt && take); if (!create_rt || !take) return;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:512 height:512 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    id ps = db_pipeline(create_rt, target);
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    uint64_t r[8 + KINDS];
    { id<MTLCommandBuffer> warm = [queue commandBuffer]; [[warm renderCommandEncoderWithDescriptor:rp] endEncoding]; [warm commit]; [warm waitUntilCompleted]; }
    take(r);   // the warm-up is not the record
    const uint64_t t0 = mach_absolute_time();
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:ps]; [enc setVertexBuffer:verts offset:0 atIndex:1];
    for (int d = 0; d < 3; d++) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    usleep(30000);
    td.width = td.height = 64;
    uint64_t a = mach_absolute_time(); id<MTLTexture> made = [dev newTextureWithDescriptor:td]; const uint64_t texNs = ticks_ns(mach_absolute_time() - a);
    CHECK(made != nil);
    [cb commit]; const uint64_t openNs = ticks_ns(mach_absolute_time() - t0);
    [cb waitUntilCompleted];
    { id<MTLCommandBuffer> brief = [queue commandBuffer]; [[brief renderCommandEncoderWithDescriptor:rp] endEncoding]; [brief commit]; [brief waitUntilCompleted]; }
    take(r);
    uint64_t in = r[3]; for (int i = 0; i < KINDS; i++) in += r[4 + i];
    printf("{\"case\":\"slowenc\",\"open_ms\":%.2f,\"measured_ms\":%.2f,\"cpu_ms\":%.2f,\"encode_ms\":%.3f,\"textures_ms\":%.3f,"
           "\"longest_ms\":%.3f,\"longest_kind\":%llu,\"passes\":%llu,\"draws\":%llu}\n", r[0] / 1e6, openNs / 1e6, r[2] / 1e6, r[3] / 1e6,
           r[4 + EK_TEX] / 1e6, r[4 + KINDS] / 1e6, r[5 + KINDS], r[6 + KINDS], r[7 + KINDS]);
    CHECK(r[0] >= 30000000ull && r[0] <= openNs);            // the long buffer, not the brief one after it
    CHECK(r[1] == 1);                                        // committed where it was made
    CHECK(r[2] > 0 && r[2] + 25000000ull < r[0]);            // the sleep is off the thread's CPU time
    CHECK(r[3] > 0);                                         // the pass and its draws
    CHECK(r[4 + EK_TEX] > 0 && r[4 + EK_TEX] <= texNs);      // the texture made while it was open
    CHECK(r[4 + KINDS] > 0 && r[4 + KINDS] <= r[4 + EK_TEX] && r[5 + KINDS] == EK_TEX);
    CHECK(r[6 + KINDS] == 1 && r[7 + KINDS] == 3);
    CHECK(in + 25000000ull < r[0]);                          // the sleep is in no plugin class: it is the caller's
    take(r); CHECK(r[0] == 0);                               // taken
    id<MTLCommandBuffer> moved = [queue commandBuffer];
    dispatch_semaphore_t committed = dispatch_semaphore_create(0);   // dispatch_sync would run the block on this thread
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ [moved commit]; dispatch_semaphore_signal(committed); });
    dispatch_semaphore_wait(committed, DISPATCH_TIME_FOREVER);
    [moved waitUntilCompleted];
    take(r); CHECK(r[0] > 0 && r[1] == 0 && r[2] == 0 && r[3] == 0);
}

// #971: Apple's GL renderer (AppleMetalOpenGLRenderer) encodes a compute dispatch before each indexed draw on this
// device (fixIndexBuffer, gldEndPrimitiveBuffer): setComputePipelineState, setBuffer:nil at 0, its pool output buffer
// at 1, setBytes of the count at 2, dispatchThreads. DRAWS such dispatches over OUTS output buffers, with a kernel
// whose function has no static or embedded samplers. Budgets: no per-dispatch lookup of the function's lists
// (NVMTL_OC_EMB_LOOKUP 0), and a buffer's device address read from Vulkan once per buffer, not per bind
// (NVMTL_OC_VA_QUERY at most OUTS plus the command buffer's ring buffers). Then a kernel with one static sampler
// still binds it at every dispatch from the pipeline's own list, and a buffer destroyed and made again in the same
// struct has its address read again.
static const uint32_t spv_k_comp[] = {   // glslangValidator -V: #version 450, local_size_x 64, empty main
    0x07230203, 0x00010000, 0x0008000b, 0x0000000b, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0005000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x00060010, 0x00000004, 0x00000011,
    0x00000040, 0x00000001, 0x00000001, 0x00030003, 0x00000002, 0x000001c2, 0x00040005, 0x00000004,
    0x6e69616d, 0x00000000, 0x00040047, 0x0000000a, 0x0000000b, 0x00000019, 0x00020013, 0x00000002,
    0x00030021, 0x00000003, 0x00000002, 0x00040015, 0x00000006, 0x00000020, 0x00000000, 0x00040017,
    0x00000007, 0x00000006, 0x00000003, 0x0004002b, 0x00000006, 0x00000008, 0x00000040, 0x0004002b,
    0x00000006, 0x00000009, 0x00000001, 0x0006002c, 0x00000007, 0x0000000a, 0x00000008, 0x00000009,
    0x00000009, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005,
    0x000100fd, 0x00010038,
};
static id k_pipeline(NSData *blob) {
    __typeof__(nvmtl_vk_compute_pipeline_create) *create = dlsym(RTLD_DEFAULT, "nvmtl_vk_compute_pipeline_create");
    Class P = NSClassFromString(@"BigSurfMTLComputePipelineState"), F = NSClassFromString(@"BigSurfMTLFunction");
    id ps = [P new], fn = [F new];
    CHECK(create && !create(spv_k_comp, sizeof spv_k_comp, ivar(ps, "_p")));
    object_setIvar(fn, class_getInstanceVariable(F, "_spirv"), blob);
    object_setIvar(ps, class_getInstanceVariable(P, "_function"), fn);
    return ps;
}
static void case_fixindex(void) {
    __typeof__(nvmtl_vk_op_counts) *op_counts = dlsym(RTLD_DEFAULT, "nvmtl_vk_op_counts");
    __typeof__(nvmtl_vk_buffer_create) *bcreate = dlsym(RTLD_DEFAULT, "nvmtl_vk_buffer_create");
    __typeof__(nvmtl_vk_buffer_destroy) *bdestroy = dlsym(RTLD_DEFAULT, "nvmtl_vk_buffer_destroy");
    __typeof__(nvmtl_vk_buffer_address) *baddr = dlsym(RTLD_DEFAULT, "nvmtl_vk_buffer_address");
    void **mainDevice = dlsym(RTLD_DEFAULT, "gNVMTLMainDevice");
    CHECK(op_counts && bcreate && bdestroy && baddr && mainDevice); if (!op_counts || !bcreate || !bdestroy || !baddr || !mainDevice) return;
    if (!*mainDevice) *mainDevice = (__bridge void *)dev;   // static samplers are made on the plugin's device
    enum { OUTS = 4 };
    const int DRAWS = env_int("FIX_DRAWS", 256);   // more for a profile
    uint64_t oc[NVMTL_OC_N] = { 0 };
    id plain = k_pipeline([NSData dataWithBytes:spv_k_comp length:sizeof spv_k_comp]);
    id<MTLBuffer> outs[OUTS];
    for (int k = 0; k < OUTS; k++) outs[k] = [dev newBufferWithLength:64 * 1024 options:MTLResourceStorageModePrivate];
    op_counts(oc);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:plain];   // the first dispatch prepares the pipeline; not timed
    [e dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int d = 0; d < DRAWS; d++) {
        const uint32_t n = 60 + (uint32_t)d;
        [e setComputePipelineState:plain];
        [e setBuffer:nil offset:0 atIndex:0];
        [e setBuffer:outs[d % OUTS] offset:0 atIndex:1];
        [e setBytes:&n length:sizeof n atIndex:2];
        [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    }
    const uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
    [e endEncoding];
    op_counts(oc);
    const uint64_t va = oc[NVMTL_OC_VA_QUERY], emb = oc[NVMTL_OC_EMB_LOOKUP];
    [cb commit]; [cb waitUntilCompleted];
    printf("{\"case\":\"fixindex\",\"dispatches\":%d,\"ns_per_dispatch\":%llu,\"va_queries\":%llu,\"emb_lookups\":%llu}\n",
           DRAWS, (unsigned long long)(ns / DRAWS), (unsigned long long)va, (unsigned long long)emb);
    fflush(stdout);
    const BOOL none = *(BOOL *)ivar(plain, "_cembNone");
    CHECK(emb == 0 && none);
    CHECK(va <= OUTS + 8);

    // a kernel with one static sampler at sampler(0): bound at every dispatch from the pipeline's list
    id samp = k_pipeline(samp_container(BSN_STAGE_KERNEL, 1, 0));
    unsigned bound = 0;
    cb = [queue commandBuffer];
    const nvk_cmdbuf *c = ivar(cb, "_c");
    e = [cb computeCommandEncoder];
    for (int d = 0; d < 3; d++) {
        [e setComputePipelineState:plain];   // binds nothing at sampler(0)
        [e dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [e setComputePipelineState:samp];
        [e dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        NSArray *__unsafe_unretained list = *(NSArray *__unsafe_unretained *)ivar(samp, "_cembSamp");
        id s = list.count ? list[0][1] : nil;
        bound += s && samp_slot(c, 0, 0) == ((nvk_sampler *)ivar(s, "_s"))->s;
    }
    [e endEncoding];
    op_counts(oc);
    CHECK(bound == 3 && oc[NVMTL_OC_EMB_LOOKUP] == 0);
    [cb commit]; [cb waitUntilCompleted];

    // the kept address belongs to the buffer it was read for
    nvk_buffer b; memset(&b, 0, sizeof b);
    CHECK(!bcreate(4096, 1, &b));
    op_counts(oc);
    const uint64_t a1 = baddr(&b), a2 = baddr(&b);
    op_counts(oc); const uint64_t q1 = oc[NVMTL_OC_VA_QUERY];
    bdestroy(&b);
    CHECK(!b.va && !b.va_buf);
    CHECK(!bcreate(4096, 1, &b));
    const uint64_t a3 = baddr(&b);
    op_counts(oc); const uint64_t q2 = oc[NVMTL_OC_VA_QUERY];
    bdestroy(&b);
    CHECK(a1 && a1 == a2 && q1 == 1 && a3 && q2 == 1);
    printf("{\"case\":\"fixindex\",\"static_bound\":%u,\"va_reads_after_remake\":%llu}\n", bound, (unsigned long long)q2);
}

// #880: the slowest encode's draws. They are the creating thread's draws while the buffer was open: a buffer drawn into
// before it and released uncommitted adds none to it. A draw that waits for its pipeline's lock, held by another thread
// (as the #892 prebuild queue holds it while it builds a variant), is a draw of 1 ms+ and the record's longest, with
// the wait in its pipeline-select part and off the thread's CPU.
static void case_slowdraws(void) {
    enum { KINDS = 8, DT = 9, D_TICKS = 0, D_N = 1, D_SEL = 2, D_BIND = 3, D_VK = 4, D_SLOW = 5, D_LONG = DT, D_LSEL, D_LBIND, D_LVK };
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    void (*take)(uint64_t[8 + KINDS]) = (void (*)(uint64_t[8 + KINDS]))dlsym(RTLD_DEFAULT, "nvmtl_slow_encode_take");
    void (*draws)(uint64_t[DT + 4]) = (void (*)(uint64_t[DT + 4]))dlsym(RTLD_DEFAULT, "nvmtl_slow_encode_draws");
    CHECK(create_rt && take && draws); if (!create_rt || !take || !draws) return;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:512 height:512 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    id ps = db_pipeline(create_rt, target);
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.normalizedCoordinates = NO;   // a pixel sampler: the draw selects a variant
    id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    uint64_t r[8 + KINDS], d[DT + 4];
    { id<MTLCommandBuffer> warm = [queue commandBuffer]; [[warm renderCommandEncoderWithDescriptor:rp] endEncoding]; [warm commit]; [warm waitUntilCompleted]; }
    take(r);
    @autoreleasepool {   // five draws into a buffer released uncommitted
        id<MTLCommandBuffer> gone = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [gone renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:ps]; [enc setVertexBuffer:verts offset:0 atIndex:1];
        for (int k = 0; k < 5; k++) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:ps]; [enc setVertexBuffer:verts offset:0 atIndex:1];
    [enc setFragmentSamplerState:samp atIndex:0];   // its first draw selects the pipeline's variant under the pipeline's lock
    dispatch_semaphore_t held = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ @synchronized (ps) { dispatch_semaphore_signal(held); usleep(30000); } });
    dispatch_semaphore_wait(held, DISPATCH_TIME_FOREVER);
    const uint64_t a = mach_absolute_time();
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    const uint64_t waitNs = ticks_ns(mach_absolute_time() - a);
    for (int k = 0; k < 2; k++) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    draws(d); take(r);
    printf("{\"case\":\"slowdraws\",\"wait_ms\":%.2f,\"open_ms\":%.2f,\"cpu_ms\":%.2f,\"draws\":%llu,\"draw_ms\":%.3f,\"select_ms\":%.3f,"
           "\"binds_ms\":%.3f,\"vk_ms\":%.3f,\"slow\":%llu,\"longest_ms\":%.3f,\"longest_select_ms\":%.3f,\"longest_binds_ms\":%.3f,"
           "\"longest_vk_ms\":%.3f,\"pages\":%llu,\"lock_waits_ms\":%.3f}\n", waitNs / 1e6, r[0] / 1e6, r[2] / 1e6, d[D_N],
           d[D_TICKS] / 1e6, d[D_SEL] / 1e6, d[D_BIND] / 1e6, d[D_VK] / 1e6, d[D_SLOW], d[D_LONG] / 1e6, d[D_LSEL] / 1e6,
           d[D_LBIND] / 1e6, d[D_LVK] / 1e6, d[7], d[8] / 1e6);
    CHECK(waitNs >= 25000000ull);                                 // the first draw waited for the pipeline's lock
    CHECK(r[1] == 1 && d[D_N] == 3 && r[7 + KINDS] == 3);         // its own three draws, not the released buffer's five
    CHECK(d[D_SLOW] == 1);                                        // one draw of 1 ms+
    CHECK(d[D_LONG] >= 25000000ull && d[D_LONG] <= waitNs);       // the waiting draw is the longest
    CHECK(d[D_LSEL] + 1000000ull >= d[D_LONG]);                   // and its time is in the pipeline select
    CHECK(d[D_LSEL] + d[D_LBIND] + d[D_LVK] <= d[D_LONG]);        // the parts lie inside their draw
    CHECK(d[D_SEL] >= d[D_LSEL] && d[D_SEL] + d[D_BIND] + d[D_VK] <= d[D_TICKS] && d[D_TICKS] <= r[0]);
    CHECK(r[2] + 20000000ull < d[D_LONG]);                        // the wait is off the thread's CPU
    // The parts' clock is a past reading of the draw's clock and moves at the scheduler's updates. Run 1121l, window 4:
    // it was 1.07 ms old when a draw of microseconds began and was updated in that draw's binds; the binds are the
    // 500 ticks since the draw's start, not the update's step.
    void (*parts)(uint64_t, uint64_t, const uint64_t[3], uint64_t, uint64_t[3]) = (void (*)(uint64_t, uint64_t, const uint64_t[3], uint64_t, uint64_t[3]))dlsym(RTLD_DEFAULT, "nvmtl_draw_parts");
    CHECK(parts); if (!parts) return;
    uint64_t p[3];
    { const uint64_t m[3] = { 8930000, 10000500, 10000500 }; parts(10000000, 10001000, m, 10000500, p); CHECK(p[0] == 0 && p[1] == 500 && p[2] == 0); }
    // An update in each part of a draw that blocks in its Vulkan draw: every part from its own mark, in order.
    { const uint64_t m[3] = { 10000200, 10000700, 10000900 }; parts(10000000, 14321000, m, 14320000, p); CHECK(p[0] == 200 && p[1] == 500 && p[2] == 4319100); }
    // No update during the draw: nothing is known about its parts, and nothing is charged.
    { const uint64_t m[3] = { 9000000, 9000000, 9000000 }; parts(10000000, 10001000, m, 9000000, p); CHECK(p[0] == 0 && p[1] == 0 && p[2] == 0); }
    // A draw that returns in its binds (no Vulkan draw mark).
    { const uint64_t m[3] = { 10000300, 10000800, 0 }; parts(10000000, 10001000, m, 10000900, p); CHECK(p[0] == 300 && p[1] == 500 && p[2] == 0); }
}

// Exercise the installed bundle's command, draw, wait and completion paths. The host double supplies only
// boot arguments and counts calls at the filesystem, sysctl, allocation and delayed-flush boundaries.
static void case_diagnostic_gates(bool stats, bool trace) {
    const char *request = getenv("NVMTL_PASSTIME_REQUEST");
    __typeof__(nvmtl_vk_pipeline_create_rt) *create_rt = dlsym(RTLD_DEFAULT, "nvmtl_vk_pipeline_create_rt");
    __typeof__(nvmtl_vk_pass_stats_take) *take = dlsym(RTLD_DEFAULT, "nvmtl_vk_pass_stats_take");
    void (*peek)(uint64_t[4]) = dlsym(RTLD_DEFAULT, "nvmtl_encode_peek");
    void (*boundary)(unsigned[4]) = dlsym(RTLD_DEFAULT, "bs_diagnostic_test_counts");
    CHECK(request && create_rt && take && peek && boundary);
    if (!request || !create_rt || !take || !peek || !boundary) return;
    FILE *marker = fopen(request, "w"); CHECK(marker != NULL); if (!marker) return; fclose(marker);
    IOSurfaceRef surfaceRef = surface(256, 256);
    id<MTLTexture> target = surface_texture(surfaceRef, 256, 256);
    id pipeline = db_pipeline(create_rt, target);
    id<MTLBuffer> verts = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    nvmtl_pass_stats st; take(&st);
    uint64_t draw = 0, times[4] = {};
    for (unsigned i = 0; i < 12; i++) @autoreleasepool {
        // Cross a real reporting interval. Requesting the texture in this interval qualifies it for #428.
        if (i == 11) { usleep(10100000); (void)surface_texture(surfaceRef, 256, 256); }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pipeline]; [enc setVertexBuffer:verts offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
        peek(times); draw += times[0];
        [cb commit]; [cb waitUntilCompleted]; CHECK(cb.status == MTLCommandBufferStatusCompleted);
        CHECK(cb.GPUEndTime >= cb.GPUStartTime);
    }
    take(&st);
    unsigned obs[4]; boundary(obs);
    CHECK((obs[0] > 0) == stats); CHECK((obs[1] > 0) == stats);
    CHECK((obs[2] > 0) == trace); CHECK((obs[3] > 0) == trace);
    CHECK((st.pools_made > 0) == stats && (st.requested > 0) == stats);
    CHECK((draw > 0) == (stats || trace));
    printf("{\"stats\":%d,\"trace\":%d,\"marker_stats\":%u,\"flip_mib_lookups\":%u,\"arena_allocations\":%u,"
           "\"scheduled_flushes\":%u,\"pass_pools\":%llu,\"requested_buffers\":%llu,\"draw_ns\":%llu}\n",
           stats, trace, obs[0], obs[1], obs[2], obs[3], st.pools_made, st.requested, draw);
    CFRelease(surfaceRef);
}
int main(int argc, char **argv) {
    if (argc >= 3 && (!strncmp(argv[2], "gates-", 6) || !strcmp(argv[2], "sampled") || !strcmp(argv[2], "fnpass") || !strcmp(argv[2], "slowenc") || !strcmp(argv[2], "slowdraws"))) setprogname("WindowServer");   // #920: the readouts are WindowServer's
    if (argc < 3) { fprintf(stderr, "usage: EncodeCostTests <BigSurfMTLDriver> encode|commit|draw|heap|planes|readonly|eperm\n"); return 2; }
    @autoreleasepool {
        if (!strcmp(argv[2], "fencekeep")) unsetenv("NVMTL_NO_POOL_REUSE");   // read at the first command buffer
        if (!dlopen(argv[1], RTLD_NOW)) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        Class D = NSClassFromString(@"BigSurfMTLDevice");
        if (!D) { fprintf(stderr, "no BigSurfMTLDevice\n"); return 3; }
        dev = class_createInstance(D, 0);   // never initialised: no accelerator port
        queue = [dev newCommandQueue]; other = [dev newCommandQueue];
        if (!queue || !other) { fprintf(stderr, "no queue (Vulkan backend down?)\n"); return 3; }
        malloc_logger = count_alloc;
        if (!strncmp(argv[2], "gates-", 6)) case_diagnostic_gates(strstr(argv[2], "stats") != NULL, strstr(argv[2], "trace") != NULL);
        else if (!strcmp(argv[2], "encode")) case_encode();
        else if (!strcmp(argv[2], "commit")) case_commit();
        else if (!strcmp(argv[2], "commitdrop")) case_commitdrop();
        else if (!strcmp(argv[2], "draw")) case_draw();
        else if (!strcmp(argv[2], "statics")) case_statics();
        else if (!strcmp(argv[2], "heap")) case_heap();
        else if (!strcmp(argv[2], "planes")) case_planes();
        else if (!strcmp(argv[2], "readonly")) case_readonly();
        else if (!strcmp(argv[2], "eperm")) case_eperm();
        else if (!strcmp(argv[2], "attrib")) case_attrib();
        else if (!strcmp(argv[2], "execsplit")) case_execsplit();
        else if (!strcmp(argv[2], "clock")) case_clock();
        else if (!strcmp(argv[2], "locks")) case_locks();
        else if (!strcmp(argv[2], "feedback")) case_feedback();
        else if (!strcmp(argv[2], "fencekeep")) case_fencekeep();
        else if (!strcmp(argv[2], "threads")) case_threads();
        else if (!strcmp(argv[2], "sampled")) case_sampled();
        else if (!strcmp(argv[2], "fnpass")) case_fnpass();
        else if (!strcmp(argv[2], "slowenc")) case_slowenc();
        else if (!strcmp(argv[2], "slowdraws")) case_slowdraws();
        else if (!strcmp(argv[2], "fixindex")) case_fixindex();
        else { fprintf(stderr, "unknown case %s\n", argv[2]); return 2; }
        malloc_logger = NULL;
    }
    fprintf(stderr, "%s: %s\n", argv[2], failures ? "FAILED" : "ok");
    fflush(stdout); fflush(stderr);
    _exit(failures ? 1 : 0);   // the uninitialised device must not reach its dealloc
}
