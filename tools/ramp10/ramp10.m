// ramp10 (#128 X5b-2): one full-screen 10-bit test pattern on one
// display, for the pipe CRC check (debug.bigsurfxe_display_pipe_crc) on the Surface.
//
//   ramp10 <display-id hex> <flat|lsb|ramp10|ramp8> <seconds>
//
// A borderless window covering the display, above everything, cursor hidden, whose layer is a CAMetalLayer of
// MTLPixelFormatBGR10A2Unorm with the display's own colour space (CGDisplayCopyColorSpace: WindowServer converts
// nothing). Every pixel gets the same code on R, G and B:
//   flat    512
//   lsb     512 + (x mod 4)          the top 8 bits constant: only the two low bits vary
//   ramp10  x * 1024 / width         a full 10-bit ramp
//   ramp8   ramp10 with the two low bits cleared
// It prints the drawable size and the codes it wrote, presents the pattern once a second (a fresh drawable each
// time) and exits after <seconds>. It needs the owner's unlocked session (a window on the console user's desktop)
// and refuses to run unless BigSurfAGDC is registered (the Surface), so it never draws on another Mac.
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum RampPattern { Flat, Lsb, Ramp10, Ramp8 };

static uint32_t code(enum RampPattern p, uint32_t x, uint32_t width)
{
    const uint32_t ramp = (uint32_t)(((uint64_t)x * 1024) / width);
    switch (p) {
    case Flat: return 512;
    case Lsb: return 512 + (x % 4);
    case Ramp10: return ramp;
    case Ramp8: return ramp & ~3u;
    }
    return 0;
}

// MTLPixelFormatBGR10A2Unorm: B in bits 9:0, G 19:10, R 29:20, A 31:30 (the 'l10r' layout), opaque.
static uint32_t pack(uint32_t c) { return (3u << 30) | (c << 20) | (c << 10) | c; }

static int usage(void)
{
    printf("usage: ramp10 <display-id hex> <flat|lsb|ramp10|ramp8> <seconds 1..600>\n");
    return 2;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        enum RampPattern p = Flat;
        if (argc != 4) return usage();
        if (!strcmp(argv[2], "flat")) p = Flat;
        else if (!strcmp(argv[2], "lsb")) p = Lsb;
        else if (!strcmp(argv[2], "ramp10")) p = Ramp10;
        else if (!strcmp(argv[2], "ramp8")) p = Ramp8;
        else return usage();
        const CGDirectDisplayID d = (CGDirectDisplayID)strtoul(argv[1], NULL, 16);
        const int seconds = atoi(argv[3]);
        if (seconds < 1 || seconds > 600) return usage();
        io_service_t agdc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfAGDC"));
        if (!agdc) { printf("ramp10 refused: BigSurfAGDC is not registered (not the Surface)\n"); return 2; }
        IOObjectRelease(agdc);
        NSScreen *target = nil;
        for (NSScreen *screen in [NSScreen screens])
            if ([screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == d) target = screen;
        if (!target) { printf("ramp10 refused: no NSScreen for display 0x%x\n", d); return 2; }
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { printf("ramp10: no Metal device\n"); return 1; }
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        const NSRect frame = target.frame;
        const CGFloat scale = target.backingScaleFactor;
        NSWindow *window = [[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered defer:NO screen:target];
        [window setFrame:frame display:NO];
        window.level = NSScreenSaverWindowLevel;
        window.opaque = YES;
        window.hasShadow = NO;
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGR10A2Unorm;
        layer.framebufferOnly = NO;   // the pattern is written into the drawable's texture
        layer.opaque = YES;
        CGColorSpaceRef space = CGDisplayCopyColorSpace(d);
        layer.colorspace = space;
        layer.contentsScale = scale;
        const uint32_t width = (uint32_t)(frame.size.width * scale), height = (uint32_t)(frame.size.height * scale);
        layer.drawableSize = CGSizeMake(width, height);
        NSView *view = window.contentView;
        view.wantsLayer = YES;
        view.layer = layer;
        layer.frame = view.bounds;
        uint32_t *row = malloc((size_t)width * 4);
        if (!row) { printf("ramp10: no memory\n"); return 1; }
        uint32_t lo = 1023, hi = 0;
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t c = code(p, x, width);
            row[x] = pack(c);
            if (c < lo) lo = c;
            if (c > hi) hi = c;
        }
        printf("ramp10 display 0x%x pattern %s drawable %ux%u scale %.1f codes", d, argv[2], width, height, (double)scale);
        for (uint32_t x = 0; x < 8 && x < width; ++x) printf(" %u", code(p, x, width));
        printf(" ... min %u max %u (R=G=B) seconds %d\n", lo, hi, seconds);
        [NSCursor hide];
        [window orderFrontRegardless];
        for (int s = 0; s <= seconds; ++s) {
            @autoreleasepool {
                id<CAMetalDrawable> drawable = [layer nextDrawable];
                if (!drawable) { printf("t %d no drawable\n", s); }
                else {
                    id<MTLTexture> tex = drawable.texture;
                    for (uint32_t y = 0; y < height && y < tex.height; ++y)
                        [tex replaceRegion:MTLRegionMake2D(0, y, MIN(width, (uint32_t)tex.width), 1) mipmapLevel:0
                                 withBytes:row bytesPerRow:(NSUInteger)width * 4];
                    id<MTLCommandQueue> queue = [device newCommandQueue];
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    [cb presentDrawable:drawable];
                    [cb commit];
                    [cb waitUntilCompleted];
                    printf("t %d presented %lux%lu\n", s, (unsigned long)tex.width, (unsigned long)tex.height);
                }
                fflush(stdout);
                if (s < seconds) [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:1.0]];
            }
        }
        [window orderOut:nil];
        [NSCursor unhide];
        free(row);
        CGColorSpaceRelease(space);
        return 0;
    }
}
