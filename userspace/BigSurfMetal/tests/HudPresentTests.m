// #937: Apple's Metal HUD draws its overlay inside the drawable's -present, which the plugin runs on its execution
// worker when the app's command buffer completes (nvmtlFinishExecution). The HUD's hook encodes a render pass into the
// drawable's IOSurface on its own queue, commits it and waits until it is scheduled (-waitUntilScheduled, or the SPI
// -commitAndWaitUntilSubmitted), then presents. That wait must not need the blocked worker: the commit submits the
// HUD's buffer itself (G-SUB submit at commit). Each case runs three frames; a frame whose app buffer does not
// complete within 5 s is a deadlock of the worker.
//
// The bundle is loaded as QueueBanFrameTests loads it (an uninitialised BigSurfMTLDevice), over the xe noop shim.
// Build:
//   xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/HudPresentTests.m -o HudPresentTests \
//     -framework Foundation -framework Metal -framework IOSurface
// Run:
//   env -i PATH=/usr/bin:/bin HOME=$T TMPDIR=$T MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl \
//     DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1 NVMTL_LOG_PATH=$T/nvmtl.log \
//     ./HudPresentTests <bundle>/Contents/MacOS/BigSurfMTLDriver
// Exits 0 when every check holds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static id<MTLDevice> dev;
static id<MTLCommandQueue> appQueue, hudQueue;
static id<MTLTexture> drawableTexture;

// The HUD's present hook: a load/store pass into the drawable's surface on the HUD's queue, then the wait.
@interface HudDrawable : NSObject <MTLDrawable> { @public BOOL submitSPI; int presented, hudScheduled; }
@end
@implementation HudDrawable
- (void)present {
    id<MTLCommandBuffer> cb = [hudQueue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = drawableTexture; rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    if (submitSPI) ((BOOL (*)(id, SEL))objc_msgSend)(cb, sel_registerName("commitAndWaitUntilSubmitted"));
    else { [cb commit]; [cb waitUntilScheduled]; }
    if (cb.status >= MTLCommandBufferStatusScheduled) hudScheduled++;
    presented++;
}
- (void)presentAtTime:(CFTimeInterval)t { (void)t; [self present]; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)d { (void)d; [self present]; }
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)h { (void)h; }
- (CFTimeInterval)presentedTime { return 0; }
- (NSUInteger)drawableID { return 1; }
@end

static void frames(BOOL submitSPI) {
    HudDrawable *d = [HudDrawable new]; d->submitSPI = submitSPI;
    for (int i = 0; i < 3; i++) {
        id<MTLCommandBuffer> cb = [appQueue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = drawableTexture; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        [cb presentDrawable:d];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [cb addCompletedHandler:^(id<MTLCommandBuffer> b) { (void)b; dispatch_semaphore_signal(done); }];
        [cb commit];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) {
            fprintf(stderr, "FAILED: %s frame %d: the app buffer did not complete in 5 s (worker blocked in -present)\n",
                    submitSPI ? "commitAndWaitUntilSubmitted" : "waitUntilScheduled", i);
            _exit(1);   // the worker stays blocked; nothing else can finish
        }
        CHECK(cb.status == MTLCommandBufferStatusCompleted);
    }
    CHECK(d->presented == 3);
    CHECK(d->hudScheduled == 3);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: HudPresentTests <BigSurfMTLDriver>\n"); return 2; }
    @autoreleasepool {
        if (!dlopen(argv[1], RTLD_NOW)) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        Class D = NSClassFromString(@"BigSurfMTLDevice");
        if (!D) { fprintf(stderr, "no BigSurfMTLDevice\n"); return 3; }
        dev = class_createInstance(D, 0);   // never initialised: no accelerator port
        appQueue = [dev newCommandQueue]; hudQueue = [dev newCommandQueue];
        if (!appQueue || !hudQueue) { fprintf(stderr, "no queue (Vulkan backend down?)\n"); return 3; }
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @64,
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @(0x42475241) /* 'BGRA' */ });
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        drawableTexture = [dev newTextureWithDescriptor:td iosurface:s plane:0];
        if (!drawableTexture) { fprintf(stderr, "no surface texture\n"); return 3; }
        frames(NO);
        frames(YES);
        CFRelease(s);
    }
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("HudPresentTests: all checks passed\n");
    return 0;
}
