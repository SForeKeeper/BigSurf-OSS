// #939: the frame meter's count of the named process's frames, through the plugin's glue (NVMTLDevice.m
// nvmtl_live_commit, nvmtl_live_drawable, nvmtl_live_watch). Run 1121h: Maps presents its drawables itself
// ([drawable present] after the commit), and the meter read "Maps 0 fps, 460 commits/s" because only the command
// buffer's -presentDrawable: was counted; Maps behind another app made no commit, so its plugin never saw the meter
// move away.
//
// The test names its own pid in org.bigsurf.framemeter.target as the meter does and reads the words the plugin
// publishes (org.bigsurf.framemeter.p<pid>.w0, .w4 and .w5). Its drawables answer -addPresentedHandler: as QuartzCore's
// do, with a presented time or with 0 for a drawable that was never shown:
//   - presents made through the command buffer (-presentDrawable:) and by the app itself (-present,
//     -presentAtTime:, -presentAfterMinimumDuration:) are each counted once;
//   - a drawable answered with a time is a frame, one answered with 0 is a present that was not shown;
//   - a second, smaller layer's presents are not added to the followed layer's;
//   - the meter naming another process turns this one off with no commit made: named again, its next window starts
//     over at seq 1.
// The plugin wraps the drawable class's present methods the first time it sees the class in -presentDrawable:
// (QuartzCore's CAMetalDrawable by name when the meter names the process), so the first frame goes through the
// command buffer.
//
// The bundle is loaded as HudPresentTests loads it (an uninitialised BigSurfMTLDevice), over the xe noop shim.
// Build:
//   xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/LivePresentTests.m -o LivePresentTests \
//     -framework Foundation -framework Metal -framework IOSurface
// Run:
//   env -i PATH=/usr/bin:/bin HOME=$T TMPDIR=$T MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl \
//     DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1 NVMTL_LOG_PATH=$T/nvmtl.log \
//     ./LivePresentTests <bundle>/Contents/MacOS/BigSurfMTLDriver
// Exits 0 when every check holds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <mach/mach_time.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <notify.h>
#include <stdio.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static int target = -1, word0 = -1, word4 = -1, word5 = -1;

static void name(uint64_t pid) { notify_set_state(target, pid); notify_post("org.bigsurf.framemeter.target"); }
static uint64_t word(int token) { uint64_t v = 0; notify_get_state(token, &v); return v; }
static unsigned seq(void) { return (unsigned)(word(word0) & 0xffff); }
static double hostSeconds(void) {
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9;
}

// A layer's drawable as the plugin sees QuartzCore's: -layer, -texture, the three present methods, and presented
// handlers that run when the test answers with the drawable's presented time (0: never shown).
@interface TestDrawable : NSObject <MTLDrawable> { @public id layerObject; id<MTLTexture> surface; int presented;
                                                    NSMutableArray *handlers; CFTimeInterval shownAt; }
@end
@implementation TestDrawable
- (id)layer { return layerObject; }
- (id<MTLTexture>)texture { return surface; }
- (void)present { presented++; }
- (void)presentAtTime:(CFTimeInterval)t { (void)t; presented++; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)d { (void)d; presented++; }
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)block {
    if (!handlers) handlers = [NSMutableArray new];
    [handlers addObject:[block copy]];
}
- (CFTimeInterval)presentedTime { return shownAt; }
- (NSUInteger)drawableID { return 0; }
- (void)answer:(CFTimeInterval)t {
    shownAt = t;
    for (MTLDrawablePresentedHandler block in handlers) block(self);
    handlers = nil;
}
@end

static id<MTLTexture> surfaceTexture(NSUInteger w, NSUInteger h) {
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @(0x42475241) /* 'BGRA' */ });
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:s plane:0];
    CFRelease(s);
    return t;
}

static int presentCalls, handlersAsked;
// One frame into `texture` of `layer`: a clear pass, committed. how 1: presented through the command buffer; 0: by
// the app itself after the commit; 2: -presentAtTime:; 3: -presentAfterMinimumDuration:. The drawable is then
// answered: shown now (1), never shown (0), or shown at the previous drawable's time (2: one refresh, two drawables).
static CFTimeInterval lastShown;
static BOOL frame(id layer, id<MTLTexture> texture, int how, int shown) {
    @autoreleasepool {
        TestDrawable *d = [TestDrawable new]; d->layerObject = layer; d->surface = texture;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = texture; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        if (how == 1) [cb presentDrawable:d];
        [cb commit];
        if (how == 0) [d present];
        if (how == 2) [d presentAtTime:hostSeconds()];
        if (how == 3) [d presentAfterMinimumDuration:0.001];
        [cb waitUntilCompleted];
        presentCalls += d->presented; handlersAsked += (int)d->handlers.count;
        const BOOL once = d->presented == 1;
        [d answer:shown == 1 ? (lastShown = hostSeconds()) : shown == 2 ? lastShown : 0];
        return once && cb.status == MTLCommandBufferStatusCompleted;
    }
}
// The words are published from a commit, on the committing thread: after each commit, a new seq is a new window.
static unsigned lastSeq, windows, counted, frames, dropped, shortWindows, total;
static void poll(void) {
    const unsigned now = seq();
    if (now == lastSeq) return;
    lastSeq = now; windows++;
    frames += (unsigned)(word(word0) >> 48); counted += (unsigned)(word(word4) >> 48); dropped += (unsigned)(word(word4) >> 32 & 0xffff);
    shortWindows += (uint32_t)word(word4) < 500000;   // the window's length, us
    total = (unsigned)(word(word5) >> 40);            // frames since the process was named
}
// A commit with nothing presented: the plugin's check of the target and its publish both run from commits.
static void commit(void) {
    @autoreleasepool { id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted]; }
    poll();
}
// Commits every 50 ms until `more` further windows are published, at most 4 s.
static BOOL publish(unsigned more) {
    const unsigned until = windows + more;
    for (int i = 0; i < 80 && windows < until; i++) { usleep(50000); commit(); }
    return windows >= until;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: LivePresentTests <BigSurfMTLDriver>\n"); return 2; }
        if (!dlopen(argv[1], RTLD_NOW)) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        Class D = objc_getClass("BigSurfMTLDevice");
        if (!D) { fprintf(stderr, "no BigSurfMTLDevice\n"); return 3; }
        dev = class_createInstance(D, 0);   // never initialised: no accelerator port
        queue = [dev newCommandQueue];
        char w[96];
        snprintf(w, sizeof w, "org.bigsurf.framemeter.p%d.w0", (int)getpid()); notify_register_check(w, &word0);
        snprintf(w, sizeof w, "org.bigsurf.framemeter.p%d.w4", (int)getpid()); notify_register_check(w, &word4);
        snprintf(w, sizeof w, "org.bigsurf.framemeter.p%d.w5", (int)getpid()); notify_register_check(w, &word5);
        if (notify_register_check("org.bigsurf.framemeter.target", &target) != NOTIFY_STATUS_OK) return 3;
        const uint64_t before = word(target);   // a meter running on this machine keeps its own target afterwards

        id big = [NSObject new], small = [NSObject new];   // the layers: the plugin only tells them apart
        id<MTLTexture> bigTexture = surfaceTexture(256, 128), smallTexture = surfaceTexture(32, 32);
        if (!queue || !bigTexture || !smallTexture) { fprintf(stderr, "no queue or surface texture\n"); return 3; }

        // Not named: presents reach the drawable, are not counted, and nothing is published.
        name(1); commit();
        CHECK(frame(big, bigTexture, 1, YES) && frame(big, bigTexture, 0, YES));
        CHECK(presentCalls == 2 && handlersAsked == 0 && word(word0) == 0);

        // Named: the next commit turns the process on. On the large layer 5 presents of each kind, every 4th never
        // shown; then 4 on the small layer. They may fall into several windows.
        name((uint64_t)getpid()); usleep(300000); commit();   // past the plugin's 250 ms between checks
        CHECK(frame(big, bigTexture, 1, YES)); poll();          // the class is seen here
        for (int i = 1; i < 20; i++) { CHECK(frame(big, bigTexture, i % 4, i % 4 != 3)); poll(); }
        for (int i = 0; i < 2; i++) { CHECK(frame(big, bigTexture, i, 2)); poll(); }   // run 1121k: the previous drawable's time again
        for (int i = 0; i < 4; i++) { CHECK(frame(small, smallTexture, i & 1, YES)); poll(); }
        CHECK(presentCalls == 2 + 26 && handlersAsked == 22);   // each present reached the drawable once
        CHECK(publish(1));
        if (windows < 2) CHECK(publish(1));
        CHECK(lastSeq == windows && windows >= 2);
        CHECK(counted == 22);    // each present once, whoever made it; the small layer's are not the app's frames
        CHECK(dropped == 7);     // 5 answered with presentedTime 0, 2 with the time of the drawable before them
        CHECK(frames == 14);     // 15 shown; the first one opens the ledger
        CHECK(total == 15 && shortWindows == 0);   // w5 counts the first one too; w4 carries each window's length

        // The meter moves to another process and back while this one makes no commit: the watch turned it off, so
        // the next commit starts a new ledger, whose first window is seq 1 and holds only the presents made since.
        name(1); usleep(500000);
        name((uint64_t)getpid()); usleep(300000);
        counted = 0; commit();
        CHECK(frame(big, bigTexture, 0, YES)); poll(); CHECK(frame(big, bigTexture, 1, YES)); poll();
        CHECK(publish(1));
        CHECK(lastSeq == 1);
        CHECK(counted == 2);

        name(before);
        if (!failures) puts("LivePresentTests: ok");
        return failures ? 1 : 0;
    }
}
