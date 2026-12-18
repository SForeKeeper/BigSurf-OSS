/*
 * Ordinary animated full-screen window for #36: makes WindowServer composite
 * continuously into the boot (GOP) framebuffer. A screen-saver-like animation
 * at a fixed frame rate in a full-screen or centred window, nothing more.
 * Runs at the login window as _windowserver: launchctl asuser 88 draw ...
 * (launchctl bsexec into loginwindow, or asuser 0, gets no screen).
 * canBecomeVisibleWithoutLogin is what lets the window reach the screen there.
 *
 * usage: draw DURATION_S FPS [SCALE]   (SCALE: window size as a fraction of the screen, default 1)
 * Logs "status <s> frames=<n> visible=<0|1> onscreen=<0|1> level=<n> window=<id> screen=<w>x<h>" every 10 s.
 *
 * cc -arch x86_64 -mmacosx-version-min=26.0 -O2 -fobjc-arc draw.m -o draw -framework AppKit
 */
#import <AppKit/AppKit.h>

@interface AnimView : NSView
@property unsigned long frames;
@end

@implementation AnimView
- (BOOL)isOpaque { return YES; }
- (void)drawRect:(NSRect)dirty
{
    NSRect b = self.bounds;
    double t = self.frames / 30.0;
    [[NSColor colorWithCalibratedHue:fmod(t / 20.0, 1.0) saturation:0.35 brightness:0.25 alpha:1] setFill];
    NSRectFill(b);
    for (int i = 0; i < 24; i++) {
        double x = (sin(t * 0.7 + i * 1.3) * 0.45 + 0.5) * (b.size.width - 220);
        double y = (cos(t * 0.5 + i * 0.9) * 0.45 + 0.5) * (b.size.height - 160);
        [[NSColor colorWithCalibratedHue:fmod(i / 24.0 + t / 15.0, 1.0) saturation:0.7 brightness:0.9 alpha:0.8] setFill];
        [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(x, y, 220, 160) xRadius:18 yRadius:18] fill];
    }
    NSString *s = [NSString stringWithFormat:@"BigSurf #36 drawing workload  frame %lu", self.frames];
    [s drawAtPoint:NSMakePoint(40, 40)
        withAttributes:@{NSFontAttributeName: [NSFont systemFontOfSize:36], NSForegroundColorAttributeName: NSColor.whiteColor}];
    self.frames++;
}
@end

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 3 && argc != 4) {
            fprintf(stderr, "usage: %s DURATION_S FPS [SCALE]\n", argv[0]);
            return 2;
        }
        double duration = atof(argv[1]), fps = atof(argv[2]), scale = argc == 4 ? atof(argv[3]) : 1.0;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        NSScreen *screen = NSScreen.mainScreen;
        if (!screen) {
            fprintf(stderr, "no screen: not connected to a WindowServer session\n");
            return 1;
        }
        NSRect frame = screen.frame;
        frame = NSInsetRect(frame, frame.size.width * (1 - scale) / 2, frame.size.height * (1 - scale) / 2);
        NSWindow *w = [[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskBorderless
                                                    backing:NSBackingStoreBuffered defer:NO];
        w.level = CGShieldingWindowLevel() + 1; /* above the login window's shield */
        w.opaque = YES;
        w.canBecomeVisibleWithoutLogin = YES; /* else the login window never shows it */
        w.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorStationary;
        AnimView *v = [[AnimView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
        w.contentView = v;
        [w orderFrontRegardless];
        NSDate *start = NSDate.date;
        __block double lastLog = -10;
        [NSTimer scheduledTimerWithTimeInterval:1.0 / fps repeats:YES block:^(NSTimer *timer) {
            double el = -start.timeIntervalSinceNow;
            if (el >= duration) {
                printf("done %.0f frames=%lu\n", el, v.frames);
                fflush(stdout);
                exit(0);
            }
            v.needsDisplay = YES;
            if (el - lastLog >= 10) {
                lastLog = el;
                printf("status %.0f frames=%lu visible=%d onscreen=%d level=%ld window=%ld screen=%.0fx%.0f\n", el, v.frames,
                       (w.occlusionState & NSWindowOcclusionStateVisible) != 0, w.isVisible, (long)w.level,
                       (long)w.windowNumber, frame.size.width, frame.size.height);
                fflush(stdout);
            }
        }];
        [NSApp run];
    }
    return 0;
}
