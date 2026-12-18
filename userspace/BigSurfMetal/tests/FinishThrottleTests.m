// #921 (SM1): CoreAnimation's throttle finish returns at submit (bigsurf-metal-opt 0x400, nvmtl_finish_rule.h), run on
// the Mac. The bundle is loaded as SurfaceLifetimeTests loads it, over the xe noop shim, with an uninitialised
// BigSurfMTLDevice; the process names itself WindowServer first (the rule is WindowServer's). libCaFinishDouble.dylib
// (tests/CaFinishDouble.cpp) exports CA::OGL::MetalContext::finish() and set_surface() and calls -waitUntilCompleted
// from them, so the production classifier resolves the real names with dladdr.
//
// The noop exec completes a batch at once, so the GPU queue is held instead: a buffer on another queue signals an
// event whose -setSignaledValue: blocks the execution worker, which finishes every submitted part. Buffers committed
// meanwhile are submitted ahead at commit and stay in flight until the hold is released.
//   on   (NVMTL_OPT=0x7ff) with the worker held: the throttle call through the double returns for the first 8
//        buffers while they are submitted and not complete; the 9th (8 parts of other buffers in flight, the bound)
//        waits; so do a direct -waitUntilCompleted (a readback caller) and finish() < read_back(). After the release
//        every wait returns with its buffer Completed, every completed handler ran once, in commit order. A buffer
//        with an encoding error waits through the double and returns with its error.
//   off  (NVMTL_OPT=0x3ff) with the worker held: the call through the double waits until the release; none returned.
// Build:
//   xcrun clang++ -target x86_64-apple-macos14.4 -std=c++17 -O0 -fno-optimize-sibling-calls -fno-omit-frame-pointer \
//     -dynamiclib tests/CaFinishDouble.cpp -o libCaFinishDouble.dylib -lobjc
//   xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/FinishThrottleTests.m -o FinishThrottleTests \
//     -framework Foundation -framework Metal -framework IOSurface
// Run (one process per case):
//   ENV="MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1"
//   env $ENV NVMTL_OPT=0x7ff ./FinishThrottleTests <bundle>/Contents/MacOS/BigSurfMTLDriver on <dir>/libCaFinishDouble.dylib
//   env $ENV NVMTL_OPT=0x3ff ./FinishThrottleTests <bundle>/Contents/MacOS/BigSurfMTLDriver off <dir>/libCaFinishDouble.dylib
// Prints one JSON line per case; exits 0 when every check holds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue, holdq, errq;
static id<MTLTexture> target;
static void (*ca_throttle)(void *), (*ca_readback)(void *);
static void (*finish_stats)(uint64_t[4]);

// An event the plugin signals from its execution worker: the signal of value 1 blocks there until released.
@interface HoldEvent : NSObject <MTLEvent> {
@public dispatch_semaphore_t entered, released; uint64_t value;
}
@end
@implementation HoldEvent
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return nil; }
- (void)setLabel:(NSString *)l { (void)l; }
- (uint64_t)signaledValue { return value; }
- (void)setSignaledValue:(uint64_t)v {
    if (v == 1) { dispatch_semaphore_signal(entered); dispatch_semaphore_wait(released, DISPATCH_TIME_FOREVER); }
    value = v;
}
@end

static HoldEvent *hold_worker(void) {
    HoldEvent *h = [HoldEvent new];
    h->entered = dispatch_semaphore_create(0); h->released = dispatch_semaphore_create(0);
    id<MTLCommandBuffer> cb = [holdq commandBuffer];
    [cb encodeSignalEvent:h value:1];
    [cb commit];
    CHECK(!dispatch_semaphore_wait(h->entered, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    return h;
}
static uint64_t stat(int i) { uint64_t s[4]; finish_stats(s); return s[i]; }
enum { S_RETURNED, S_BOUND, S_ERROR };
static double now_ms(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e6; }

static NSLock *order_lock;
static NSMutableArray<NSNumber *> *order;
// A buffer as CoreAnimation's flush leaves it: one clear pass on a private target, a completed handler, committed.
static id<MTLCommandBuffer> committed(int tag) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
        (void)b; [order_lock lock]; [order addObject:@(tag)]; [order_lock unlock];
    }];
    [cb commit];
    return cb;
}
// Runs fn(cb) on another thread; the semaphore is signalled when it returns.
static dispatch_semaphore_t in_background(void (*fn)(void *), id<MTLCommandBuffer> cb) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    void *p = (__bridge_retained void *)cb;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        fn(p); CFRelease(p); dispatch_semaphore_signal(done);
    });
    return done;
}
static void direct_wait(void *cb) { [(__bridge id<MTLCommandBuffer>)cb waitUntilCompleted]; }
static int returned_within(dispatch_semaphore_t s, int ms) {
    return !dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * NSEC_PER_MSEC));
}

static void case_on(void) {
    enum { N = 9 };
    HoldEvent *h = hold_worker();
    id<MTLCommandBuffer> b[N];
    int early = 0, not_complete_at_return = 0;
    double slowest = 0;
    for (int i = 0; i < N - 1; i++) {
        b[i] = committed(i + 1);
        const double t = now_ms();
        ca_throttle((__bridge void *)b[i]);   // the worker is held: only an early return comes back
        const double dt = now_ms() - t; if (dt > slowest) slowest = dt;
        early++;
        not_complete_at_return += b[i].status == MTLCommandBufferStatusScheduled;
    }
    CHECK(stat(S_RETURNED) == N - 1 && stat(S_BOUND) == 0);
    CHECK(not_complete_at_return == N - 1);
    [order_lock lock]; CHECK(order.count == 0); [order_lock unlock];   // nothing completed, no handler ran
    // the 9th: 8 parts of the others in flight, the bound: it waits like any caller
    b[N - 1] = committed(N);
    dispatch_semaphore_t ninth = in_background(ca_throttle, b[N - 1]);
    // readback callers: a direct wait, and finish() from a caller that is not set_surface()
    dispatch_semaphore_t direct = in_background(direct_wait, b[0]);
    dispatch_semaphore_t readback = in_background(ca_readback, b[1]);
    CHECK(!returned_within(ninth, 300) && !returned_within(direct, 1) && !returned_within(readback, 1));
    CHECK(stat(S_BOUND) == 1);
    CHECK(b[0].status != MTLCommandBufferStatusCompleted);
    dispatch_semaphore_signal(h->released);
    CHECK(returned_within(ninth, 5000) && returned_within(direct, 5000) && returned_within(readback, 5000));
    for (int i = 0; i < N; i++) [b[i] waitUntilCompleted];
    int completed = 0; for (int i = 0; i < N; i++) completed += b[i].status == MTLCommandBufferStatusCompleted && !b[i].error;
    CHECK(completed == N);
    [order_lock lock];
    int in_order = order.count == N; for (NSUInteger i = 0; in_order && i < order.count; i++) in_order = order[i].intValue == (int)i + 1;
    const unsigned long handled = order.count;
    [order_lock unlock];
    CHECK(in_order);
    // a failed buffer: its error reaches the throttle caller, which waits for completion
    id<MTLCommandBuffer> e = [errq commandBuffer];
    ((void (*)(id, SEL, NSError *))objc_msgSend)(e, sel_registerName("nvmtlRecordEncodingError:"),
        [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal userInfo:nil]);
    [e commit];
    const uint64_t r0 = stat(S_RETURNED);
    ca_throttle((__bridge void *)e);
    CHECK(e.status == MTLCommandBufferStatusError && e.error != nil);
    CHECK(stat(S_ERROR) == 1 && stat(S_RETURNED) == r0);
    // the worker free: a throttle call returns at submit or finds the buffer complete; either way its handler runs once
    id<MTLCommandBuffer> f = committed(N + 1);
    ca_throttle((__bridge void *)f);
    [f waitUntilCompleted];
    CHECK(f.status == MTLCommandBufferStatusCompleted);
    printf("{\"case\":\"on\",\"returned_at_submit\":%d,\"slowest_return_ms\":%.2f,\"scheduled_not_complete_at_return\":%d,"
           "\"waited_at_bound\":%llu,\"completed\":%d,\"handlers\":%lu,\"handlers_in_order\":%d,\"error_waits\":%llu}\n",
           early, slowest, not_complete_at_return, stat(S_BOUND), completed, handled, in_order, stat(S_ERROR));
}

static void case_off(void) {
    HoldEvent *h = hold_worker();
    id<MTLCommandBuffer> cb = committed(1);
    dispatch_semaphore_t s = in_background(ca_throttle, cb);
    const int early = returned_within(s, 300);
    CHECK(!early);
    dispatch_semaphore_signal(h->released);
    CHECK(early || returned_within(s, 5000));
    CHECK(cb.status == MTLCommandBufferStatusCompleted && stat(S_RETURNED) == 0 && stat(S_BOUND) == 0);
    printf("{\"case\":\"off\",\"returned_before_release\":%d,\"returned_at_submit\":%llu,\"completed\":%d}\n", early,
           stat(S_RETURNED), cb.status == MTLCommandBufferStatusCompleted);
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: FinishThrottleTests <BigSurfMTLDriver> on|off <libCaFinishDouble.dylib>\n"); return 2; }
    setprogname("WindowServer");   // before the bundle reads it
    alarm(60);   // a wait that should have returned at submit would hang on the held worker
    @autoreleasepool {
        if (!dlopen(argv[1], RTLD_NOW)) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        void *d = dlopen(argv[3], RTLD_NOW);
        if (!d) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        ca_throttle = dlsym(d, "ca_double_throttle"); ca_readback = dlsym(d, "ca_double_readback");
        finish_stats = dlsym(RTLD_DEFAULT, "nvmtl_finish_stats");
        if (!ca_throttle || !ca_readback || !finish_stats) { fprintf(stderr, "missing symbols\n"); return 3; }
        Class D = NSClassFromString(@"BigSurfMTLDevice");
        if (!D) { fprintf(stderr, "no BigSurfMTLDevice\n"); return 3; }
        dev = class_createInstance(D, 0);   // never initialised: no accelerator port
        queue = [dev newCommandQueue]; holdq = [dev newCommandQueue]; errq = [dev newCommandQueue];
        if (!queue || !holdq || !errq) { fprintf(stderr, "no queue (Vulkan backend down?)\n"); return 3; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
        target = [dev newTextureWithDescriptor:td];
        order_lock = [NSLock new]; order = [NSMutableArray new];
        if (!strcmp(argv[2], "on")) case_on();
        else if (!strcmp(argv[2], "off")) case_off();
        else { fprintf(stderr, "unknown case %s\n", argv[2]); return 2; }
    }
    fprintf(stderr, "%s: %s\n", argv[2], failures ? "FAILED" : "ok");
    fflush(stdout); fflush(stderr);
    _exit(failures ? 1 : 0);   // the uninitialised device must not reach its dealloc
}
