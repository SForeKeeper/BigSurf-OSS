// #880: IOSurface textures stay bound for their surface's life. The bundle is loaded as EncodeCostTests loads it, over
// the xe noop shim, with an uninitialised BigSurfMTLDevice; a compositor-like workload asks for one texture per
// IOSurface per frame (CoreAnimation's per-frame wrappers) and commits once per frame.
//   steady  N = 32, 64, 65, 200 distinct surfaces (below, at and above the old 64-entry table) for 30 frames: after the
//           first frame no import (userptr bind) and no release (unbind) at all, every wrapper served from the table,
//           bytes bound within the budget. Then the surfaces' owner lets go: once unused for the orphan grace
//           (NVMTL_SURFACE_KEEP_ORPHAN_NS) every entry goes at the next sweep, on the keep queue (not the encoding
//           thread), and the table is empty.
//   reuse   a surface freed and a new one made after it (macOS gives it the same ID and address at once): while the
//           orphaned entry is kept, a new surface does not get its ID; after the entry goes, the new surface gets its
//           own import over its own pages, never the old entry. Every backing texture retains its surface, so an ID
//           cannot come back while an entry or a cached texture over it lives.
//   volatile a cold kept surface marked volatile is given up at a sweep; a held, cold, non-volatile one stays.
//   budget  (run with NVMTL_SURFACE_KEEP_MB=1) 100 hot 16 KB surfaces, over the 1 MB budget: no entry is evicted while
//           all are hot; after they cool, a new hot set evicts old ones in batches, on the keep queue, never one of
//           the new set, and the new set then runs with no import. An evicted texture's last reference may be one
//           the device's weak surface cache took on this thread (NSMapTable reads its live values when it grows);
//           its pages are still unbound on the keep queue.
//   held    a wrapper its caller still holds when the table gives the backing up: the caller's release is the last
//           one, on the caller's thread, and the surface's pages are unbound on the keep queue.
//   reclaim (NVMTL_SURFACE_KEEP_MB=1) the device's weak surface cache grows while evicted textures wait on the keep
//           queue, and the queue lets go while NSMapTable's reclaim holds one in its own pool: that pool's pop, inside
//           newTextureWithDescriptor:iosurface:plane:, is the last release. Unbound on the keep queue.
//   rehash  (NVMTL_SURFACE_KEEP_MB=1) the cache rehashes while every evicted texture still waits on the keep queue:
//           the rehash leaves them in the caller's autorelease pool, whose drain is their last release. Unbound on
//           the keep queue.
//           Both hold the keep queue: the first evicted texture to go blocks in its sentinel's dealloc, on the queue.
//
// Build: xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/SurfaceLifetimeTests.m \
//          -o SurfaceLifetimeTests -framework Foundation -framework Metal -framework IOSurface
// Run (one process per case):
//   ENV="MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1"
//   env $ENV ./SurfaceLifetimeTests <bundle>/Contents/MacOS/BigSurfMTLDriver steady|reuse|volatile|held
//   env $ENV NVMTL_SURFACE_KEEP_MB=1 ./SurfaceLifetimeTests <bundle>/Contents/MacOS/BigSurfMTLDriver budget|reclaim|rehash
// Prints one JSON line per check group; exits 0 when every check holds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../plugin/nvmtl_vk.h"
#include "../plugin/nvmtl_surface_keep.h"

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static pthread_t g_main;
static void (*keep_stats)(unsigned long long[16]);
static void (*import_counts)(uint64_t[2]);
// Surface unbinds run [0] on the keep queue, [1] on any other thread; [2] those of [0] another thread's last release
// handed over (#987).
static void (*unbind_counts)(uint64_t[3]);

// Freed with the texture it is attached to: says on which thread that texture object went. The unbind of its surface's
// pages is counted by unbind_counts: it runs on the keep queue also when the object goes on another thread.
static _Atomic unsigned g_gone, g_gone_on_main;
// The gate (reclaim, rehash): once armed, the first sentinel to go off the main thread waits here, which holds the
// keep queue inside that texture's release until gate_open().
static _Atomic int g_gate_armed, g_gate_in;
static dispatch_semaphore_t g_gate;
@interface Sentinel : NSObject
@property (nonatomic) int tag;
@end
@implementation Sentinel
- (void)dealloc {
    atomic_fetch_add(&g_gone, 1);
    if (pthread_equal(pthread_self(), g_main)) atomic_fetch_add(&g_gone_on_main, 1);
    else if (atomic_exchange(&g_gate_armed, 0)) { atomic_store(&g_gate_in, 1); dispatch_semaphore_wait(g_gate, DISPATCH_TIME_FOREVER); }
}
@end
static char sentinel_key;

static void *ivar(id obj, const char *name) {
    Ivar v = class_getInstanceVariable(object_getClass(obj), name);
    if (!v) { fprintf(stderr, "no ivar %s\n", name); _exit(3); }
    return (uint8_t *)(__bridge void *)obj + ivar_getOffset(v);
}
static IOSurfaceRef surface(int w, int h) {
    return IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(w * 4), (id)kIOSurfacePixelFormat: @(0x42475241u) /* 'BGRA' */ });
}
static uint64_t imports(void) { uint64_t c[2]; import_counts(c); return c[0] + c[1]; }
static unsigned long long stat(int i) { unsigned long long s[16]; keep_stats(s); return s[i]; }
enum { S_COUNT, S_BYTES, S_COUNT_MAX, S_BYTES_MAX, S_EVICTED, S_ORPHANED, S_VOLATILE, S_IDLE, S_REPLACED, S_REFUSED, S_OVER,
       S_PENDING, S_PENDING_MAX, S_RELEASED, S_SWEEPS, S_BUDGET };

// The backing texture of a wrapper: the wrapper itself (a fresh import) or the view's parent.
static id backing_of(id<MTLTexture> t) {
    id p = *(__unsafe_unretained id *)ivar(t, "_parent");
    return p ? p : t;
}
// One frame: a wrapper per surface, as CoreAnimation asks each frame, then one commit. Sentinels go on new backings.
static void frame(IOSurfaceRef *s, unsigned n, int tag) {
    @autoreleasepool {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        for (unsigned i = 0; i < n; i++) {
            td.width = IOSurfaceGetWidth(s[i]); td.height = IOSurfaceGetHeight(s[i]);
            id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:s[i] plane:0];
            CHECK(t); if (!t) continue;
            id b = backing_of(t);
            CHECK(*(BOOL *)ivar(b, "_hostOn"));
            if (!objc_getAssociatedObject(b, &sentinel_key)) {
                Sentinel *x = [Sentinel new]; x.tag = tag;
                objc_setAssociatedObject(b, &sentinel_key, x, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            }
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb commit]; [cb waitUntilCompleted];
    }
}
// Commits until a sweep has run after `after` and the keep queue is empty (at most 4 s).
static void sweep(void) {
    const unsigned long long before = stat(S_SWEEPS);
    for (int i = 0; i < 400; i++) {
        @autoreleasepool { id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted]; }
        if (stat(S_SWEEPS) > before && !stat(S_PENDING)) { usleep(20000); if (!stat(S_PENDING)) return; }
        usleep(10000);
    }
    CHECK(!"no sweep within 4 s");
}
static void drain(void) { for (int i = 0; i < 300 && stat(S_PENDING); i++) usleep(10000); usleep(20000); CHECK(!stat(S_PENDING)); }
// Lets an orphaned entry's grace run out with no use; the next sweep() gives it up.
static void orphan_grace(void) { usleep((useconds_t)(NVMTL_SURFACE_KEEP_ORPHAN_NS / 1000 + 200000)); }

static void case_steady(void) {
    const unsigned sizes[] = { 32, 64, 65, 200 };
    for (unsigned c = 0; c < sizeof sizes / sizeof sizes[0]; c++) {
        const unsigned n = sizes[c];
        IOSurfaceRef s[200];
        for (unsigned i = 0; i < n; i++) { s[i] = surface(64 + (i % 4) * 16, 64); CHECK(s[i]); }
        atomic_store(&g_gone, 0); atomic_store(&g_gone_on_main, 0);
        const uint64_t i0 = imports();
        const unsigned long long ev0 = stat(S_EVICTED), rel0 = stat(S_RELEASED), ref0 = stat(S_REFUSED);
        frame(s, n, 1);
        const uint64_t first = imports() - i0;
        const unsigned long long rel1 = stat(S_RELEASED);
        for (int f = 0; f < 30; f++) frame(s, n, 1);
        const uint64_t steady = imports() - i0 - first;
        const unsigned long long evicted = stat(S_EVICTED) - ev0, released = stat(S_RELEASED) - rel1, refused = stat(S_REFUSED) - ref0;
        const unsigned long long count = stat(S_COUNT), bytes = stat(S_BYTES);
        CHECK(first == n && steady == 0 && evicted == 0 && released == 0 && refused == 0 && atomic_load(&g_gone) == 0);
        CHECK(count == n && bytes <= stat(S_BUDGET));
        (void)rel0;
        // The owner lets go: the table's references are the last ones; a sweep within the grace keeps every entry,
        // the first sweep after it gives every entry up.
        for (unsigned i = 0; i < n; i++) CFRelease(s[i]);
        const unsigned long long orph0 = stat(S_ORPHANED);
        sweep();
        CHECK(stat(S_ORPHANED) == orph0 && stat(S_COUNT) == n);
        orphan_grace();
        sweep();
        const unsigned long long orphaned = stat(S_ORPHANED) - orph0;
        CHECK(orphaned == n && stat(S_COUNT) == 0 && stat(S_BYTES) == 0);
        CHECK(atomic_load(&g_gone) == n && atomic_load(&g_gone_on_main) == 0);   // unbound off the encoding thread
        printf("{\"case\":\"steady\",\"surfaces\":%u,\"first_frame_imports\":%llu,\"steady_imports\":%llu,\"evicted\":%llu,"
               "\"steady_releases\":%llu,\"kept\":%llu,\"bound_kb\":%llu,\"orphaned\":%llu,\"freed\":%u,\"freed_on_main\":%u}\n",
               n, (unsigned long long)first, (unsigned long long)steady, evicted, released, count, bytes >> 10, orphaned,
               atomic_load(&g_gone), atomic_load(&g_gone_on_main));
    }
}

static void case_reuse(void) {
    IOSurfaceRef a = surface(256, 256);
    frame(&a, 1, 1);
    void *const base_a = IOSurfaceGetBaseAddress(a); const IOSurfaceID id_a = IOSurfaceGetID(a);
    atomic_store(&g_gone, 0);
    CFRelease(a);
    for (int i = 0; i < 8; i++) {   // the kept entry's texture holds a's wrapper: its ID is not handed out
        IOSurfaceRef c = surface(256, 256);
        CHECK(IOSurfaceGetID(c) != id_a);
        CFRelease(c);
    }
    orphan_grace();
    sweep();
    CHECK(atomic_load(&g_gone) == 1 && stat(S_COUNT) == 0);
    int same_address = 0, same_id = 0, tries = 0;
    for (; tries < 8; tries++) @autoreleasepool {   // the allocator may hand the freed pages' address out again
        IOSurfaceRef b = surface(256, 256);
        const uint64_t i0 = imports();
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:b plane:0];
        CHECK(t);
        if (t) {
            id bk = backing_of(t);
            CHECK(imports() - i0 == 1);   // its own import
            CHECK(*(IOSurfaceRef *)ivar(bk, "_surf") == b && ((nvk_buffer *)ivar(bk, "_hostBuf"))->map == IOSurfaceGetBaseAddress(b));
            same_address |= IOSurfaceGetBaseAddress(b) == base_a;
            same_id |= IOSurfaceGetID(b) == id_a;   // macOS hands a freed surface's ID out again at once
        }
        t = nil;
        CFRelease(b);
        if (same_address && same_id) break;
    }
    sweep();
    printf("{\"case\":\"reuse\",\"same_address_seen\":%d,\"same_id_seen\":%d,\"tries\":%d,\"kept_after\":%llu}\n", same_address,
           same_id, tries + 1, stat(S_COUNT));
}

static void case_volatile(void) {
    IOSurfaceRef s[2] = { surface(128, 128), surface(128, 128) };
    frame(s, 2, 1);
    atomic_store(&g_gone, 0);
    uint32_t old = 0;
    CHECK(IOSurfaceSetPurgeable(s[0], kIOSurfacePurgeableVolatile, &old) == kIOReturnSuccess);
    usleep(1100000);   // both cold for longer than a sweep interval
    const unsigned long long v0 = stat(S_VOLATILE);
    sweep(); sweep();
    CHECK(stat(S_VOLATILE) - v0 == 1 && atomic_load(&g_gone) == 1 && atomic_load(&g_gone_on_main) == 0);
    CHECK(stat(S_COUNT) == 1);   // the non-volatile one stays while its owner holds it
    IOSurfaceSetPurgeable(s[0], kIOSurfacePurgeableNonVolatile, &old);
    const uint64_t i0 = imports();
    frame(s, 2, 2);   // the volatile one comes back with an import, the other is still bound
    CHECK(imports() - i0 == 1);
    printf("{\"case\":\"volatile\",\"given_up\":%llu,\"kept\":%llu,\"reimports\":%llu}\n", stat(S_VOLATILE) - v0, stat(S_COUNT),
           (unsigned long long)(imports() - i0));
    CFRelease(s[0]); CFRelease(s[1]);
}

static void case_budget(void) {
    enum { OLD = 100, NEW = 40 };
    IOSurfaceRef old[OLD], fresh[NEW];
    for (unsigned i = 0; i < OLD; i++) old[i] = surface(64, 64);
    for (unsigned i = 0; i < NEW; i++) fresh[i] = surface(64, 64);
    atomic_store(&g_gone, 0); atomic_store(&g_gone_on_main, 0);
    uint64_t u0[3], u1[3]; unbind_counts(u0);
    const uint64_t i0 = imports();
    for (int f = 0; f < 10; f++) frame(old, OLD, 1);   // all hot: over the budget, nothing evicted
    const uint64_t hot_imports = imports() - i0;
    CHECK(stat(S_BUDGET) == (1u << 20));   // read at the first put
    const unsigned long long over = stat(S_OVER);
    CHECK(hot_imports == OLD && stat(S_EVICTED) == 0 && atomic_load(&g_gone) == 0 && over > 0 && stat(S_COUNT) == OLD);
    usleep(300000);   // the old set cools
    const uint64_t i1 = imports();
    frame(fresh, NEW, 2);
    drain();
    const unsigned long long evicted = stat(S_EVICTED);
    const uint64_t i2 = imports();
    for (int f = 0; f < 10; f++) frame(fresh, NEW, 2);
    drain();
    CHECK(i2 - i1 == NEW && imports() == i2);   // the new set: imported once, never evicted
    unbind_counts(u1);
    CHECK(evicted > 0 && stat(S_EVICTED) == evicted && atomic_load(&g_gone) == evicted);
    CHECK(u1[0] - u0[0] == evicted && u1[1] == u0[1]);   // every evicted surface unbound, on the keep queue
    CHECK(u1[2] - u0[2] == atomic_load(&g_gone_on_main));   // handed over by each last release on this thread
    CHECK(stat(S_BYTES) <= stat(S_BUDGET) && stat(S_COUNT) == OLD + NEW - evicted);
    printf("{\"case\":\"budget\",\"budget_kb\":%llu,\"hot_over\":%llu,\"evicted\":%llu,\"freed_on_main\":%u,"
           "\"unbound_on_queue\":%llu,\"unbound_elsewhere\":%llu,\"bound_kb\":%llu,\"new_set_reimports\":%llu,\"entries\":%llu}\n",
           stat(S_BUDGET) >> 10, over, evicted, atomic_load(&g_gone_on_main), (unsigned long long)(u1[0] - u0[0]),
           (unsigned long long)(u1[1] - u0[1]), stat(S_BYTES) >> 10, (unsigned long long)(imports() - i2), stat(S_COUNT));
    for (unsigned i = 0; i < OLD; i++) CFRelease(old[i]);
    for (unsigned i = 0; i < NEW; i++) CFRelease(fresh[i]);
}

// One wrapper, as frame() asks for it; a sentinel goes on a new backing when tag is not 0. Returns the backing, unretained.
static void *wrapper(IOSurfaceRef s, int tag) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                     width:IOSurfaceGetWidth(s) height:IOSurfaceGetHeight(s) mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:s plane:0];
    CHECK(t); if (!t) return NULL;
    id b = backing_of(t);
    CHECK(*(BOOL *)ivar(b, "_hostOn"));
    if (tag && !objc_getAssociatedObject(b, &sentinel_key)) {
        Sentinel *x = [Sentinel new]; x.tag = tag;
        objc_setAssociatedObject(b, &sentinel_key, x, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return (__bridge void *)b;
}
// GATE_OLD kept surfaces (within the 1 MB budget), cold, then one surface as large as the budget: its put gives every
// old entry up. The first of them to go holds the keep queue; the others wait on it, alive. Only the old set carries
// sentinels. Returns the evictions before the scene.
enum { GATE_OLD = 60, GATE_FRESH = 80 };
static void *g_gate_old[GATE_OLD];
static void gate_open(void) { dispatch_semaphore_signal(g_gate); }
static unsigned long long gate_scene(IOSurfaceRef *old, IOSurfaceRef *big) {
    @autoreleasepool { for (unsigned i = 0; i < GATE_OLD; i++) { old[i] = surface(64, 64); g_gate_old[i] = wrapper(old[i], 1); } }
    CHECK(stat(S_BUDGET) == (1u << 20) && stat(S_COUNT) == GATE_OLD);
    usleep(300000);   // the old set cools
    const unsigned long long ev0 = stat(S_EVICTED);
    atomic_store(&g_gone, 0); atomic_store(&g_gone_on_main, 0);
    g_gate = dispatch_semaphore_create(0); atomic_store(&g_gate_armed, 1);
    *big = surface(512, 512);
    @autoreleasepool { wrapper(*big, 0); }
    for (int i = 0; i < 400 && !atomic_load(&g_gate_in); i++) usleep(10000);
    CHECK(atomic_load(&g_gate_in) && stat(S_EVICTED) - ev0 == GATE_OLD && atomic_load(&g_gone) == 1 && stat(S_PENDING) == GATE_OLD);
    return ev0;
}
static void gate_result(const char *name, unsigned long long ev0, const uint64_t u0[3], unsigned on_main) {
    uint64_t u1[3];
    drain();
    unbind_counts(u1);
    const unsigned long long evicted = stat(S_EVICTED) - ev0;
    CHECK(atomic_load(&g_gone) == GATE_OLD && atomic_load(&g_gone_on_main) == on_main);   // the last releases, on this thread
    CHECK(u1[0] - u0[0] == evicted && u1[1] == u0[1]);   // every evicted surface unbound, on the keep queue
    CHECK(u1[2] - u0[2] == on_main);   // handed over by each last release on this thread
    printf("{\"case\":\"%s\",\"evicted\":%llu,\"freed_on_main\":%u,\"unbound_on_queue\":%llu,\"handed_over\":%llu,"
           "\"unbound_elsewhere\":%llu}\n", name, evicted, atomic_load(&g_gone_on_main), (unsigned long long)(u1[0] - u0[0]),
           (unsigned long long)(u1[2] - u0[2]), (unsigned long long)(u1[1] - u0[1]));
}

// -autorelease of BigSurfMTLTexture, in this case only: at NSMapTable's first read of an old texture on the main thread
// (its reclaim, when the cache grows) the keep queue is let go and runs dry before the read returns, so the reference
// the read holds becomes that texture's last.
extern void *_objc_rootAutorelease(void *);
static _Atomic int g_reclaim_watch, g_reclaim_hit;
static void *texture_autorelease(void *self, SEL _cmd) {
    (void)_cmd;
    if (atomic_load(&g_reclaim_watch) && pthread_equal(pthread_self(), g_main)) {
        int old = 0;
        for (unsigned i = 0; i < GATE_OLD && !old; i++) old = g_gate_old[i] == self;
        if (old && !atomic_exchange(&g_reclaim_hit, 1)) {
            gate_open();
            for (int i = 0; i < 400 && stat(S_PENDING); i++) usleep(10000);
        }
    }
    return _objc_rootAutorelease(self);
}
static void case_reclaim(void) {
    IOSurfaceRef old[GATE_OLD], big, fresh[GATE_FRESH];
    class_addMethod(NSClassFromString(@"BigSurfMTLTexture"), sel_registerName("autorelease"), (IMP)texture_autorelease, "@@:");
    uint64_t u0[3]; unbind_counts(u0);
    const unsigned long long ev0 = gate_scene(old, &big);
    atomic_store(&g_reclaim_watch, 1);
    @autoreleasepool { for (unsigned i = 0; i < GATE_FRESH; i++) { fresh[i] = surface(64, 64); wrapper(fresh[i], 0); } }   // the cache grows
    atomic_store(&g_reclaim_watch, 0);
    CHECK(atomic_load(&g_reclaim_hit));
    gate_result("reclaim", ev0, u0, 1);
    for (unsigned i = 0; i < GATE_OLD; i++) CFRelease(old[i]);
    for (unsigned i = 0; i < GATE_FRESH; i++) CFRelease(fresh[i]);
    CFRelease(big);
}
static void case_rehash(void) {
    IOSurfaceRef old[GATE_OLD], big, fresh[GATE_FRESH];
    uint64_t u0[3]; unbind_counts(u0);
    const unsigned long long ev0 = gate_scene(old, &big);
    @autoreleasepool {
        for (unsigned i = 0; i < GATE_FRESH; i++) { fresh[i] = surface(64, 64); wrapper(fresh[i], 0); }   // the cache rehashes
        CHECK(atomic_load(&g_gone) == 1);
        gate_open();
        drain();   // the keep queue has let go of every evicted texture
        CHECK(atomic_load(&g_gone) == 1);   // and none went: the rehash left them in this pool
    }
    gate_result("rehash", ev0, u0, GATE_OLD - 1);
    for (unsigned i = 0; i < GATE_OLD; i++) CFRelease(old[i]);
    for (unsigned i = 0; i < GATE_FRESH; i++) CFRelease(fresh[i]);
    CFRelease(big);
}

static void case_held(void) {
    IOSurfaceRef s = surface(128, 128);
    frame(&s, 1, 1);
    id<MTLTexture> t = nil;
    @autoreleasepool {   // the plugin's cache lookup leaves the backing in this pool
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:128 height:128 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        t = [dev newTextureWithDescriptor:td iosurface:s plane:0];
        CHECK(t && *(__unsafe_unretained id *)ivar(t, "_parent"));   // a view of the kept backing
    }
    atomic_store(&g_gone, 0); atomic_store(&g_gone_on_main, 0);
    uint64_t u0[3], u1[3]; unbind_counts(u0);
    uint32_t old = 0;
    CHECK(IOSurfaceSetPurgeable(s, kIOSurfacePurgeableVolatile, &old) == kIOReturnSuccess);
    usleep(1100000);   // cold for longer than a sweep interval
    const unsigned long long v0 = stat(S_VOLATILE);
    sweep();   // one: an empty table queues no further sweep
    CHECK(stat(S_VOLATILE) - v0 == 1 && stat(S_COUNT) == 0 && atomic_load(&g_gone) == 0);   // given up; the wrapper holds it
    t = nil;   // the last reference, let go here
    drain();
    unbind_counts(u1);
    CHECK(atomic_load(&g_gone) == 1 && atomic_load(&g_gone_on_main) == 1);
    CHECK(u1[0] - u0[0] == 1 && u1[1] == u0[1] && u1[2] - u0[2] == 1);   // handed over: unbound on the keep queue
    printf("{\"case\":\"held\",\"given_up\":%llu,\"freed_on_main\":%u,\"unbound_on_queue\":%llu,\"unbound_elsewhere\":%llu}\n",
           stat(S_VOLATILE) - v0, atomic_load(&g_gone_on_main), (unsigned long long)(u1[0] - u0[0]), (unsigned long long)(u1[1] - u0[1]));
    IOSurfaceSetPurgeable(s, kIOSurfacePurgeableNonVolatile, &old);
    CFRelease(s);
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: SurfaceLifetimeTests <BigSurfMTLDriver> steady|reuse|volatile|budget|held|reclaim|rehash\n"); return 2; }
    g_main = pthread_self();
    @autoreleasepool {
        if (!dlopen(argv[1], RTLD_NOW)) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        keep_stats = dlsym(RTLD_DEFAULT, "nvmtl_surface_keep_stats");
        import_counts = dlsym(RTLD_DEFAULT, "nvmtl_vk_host_import_counts");
        unbind_counts = dlsym(RTLD_DEFAULT, "nvmtl_surface_unbind_counts");
        if (!keep_stats || !import_counts || !unbind_counts) {
            fprintf(stderr, "no nvmtl_surface_keep_stats / nvmtl_vk_host_import_counts / nvmtl_surface_unbind_counts\n"); return 3; }
        Class D = NSClassFromString(@"BigSurfMTLDevice");
        if (!D) { fprintf(stderr, "no BigSurfMTLDevice\n"); return 3; }
        dev = class_createInstance(D, 0);   // never initialised: no accelerator port
        queue = [dev newCommandQueue];
        if (!queue) { fprintf(stderr, "no queue (Vulkan backend down?)\n"); return 3; }
        if (!strcmp(argv[2], "steady")) case_steady();
        else if (!strcmp(argv[2], "reuse")) case_reuse();
        else if (!strcmp(argv[2], "volatile")) case_volatile();
        else if (!strcmp(argv[2], "budget")) case_budget();
        else if (!strcmp(argv[2], "held")) case_held();
        else if (!strcmp(argv[2], "reclaim")) case_reclaim();
        else if (!strcmp(argv[2], "rehash")) case_rehash();
        else { fprintf(stderr, "unknown case %s\n", argv[2]); return 2; }
    }
    fprintf(stderr, "%s: %s\n", argv[2], failures ? "FAILED" : "ok");
    fflush(stdout); fflush(stderr);
    _exit(failures ? 1 : 0);   // the uninitialised device must not reach its dealloc
}
