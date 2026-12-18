// BigSurf TCC Probe (org.bigsurf.tcc-probe): a third-party app that asks for the microphone once and quits
// after 20 s. It exists so a Surface run can watch tccd decide a microphone request from an app outside
// BigSurfAMFI's two prefixes (#1073). Built and ad-hoc signed by tools/build-tcc-probe.py; started from the
// console user's session with `open`, so LaunchServices makes the app its own responsible process.
//
// What the run reads is tccd's, not the app's: with AMFI's platform stamp on this binary, tccd 25G241 logs
// "CS_PLATFORM_BINARY set but not AppleSigned; prompt policy is Deny" and denies without a prompt; with stock
// AMFI it logs AUTHREQ_PROMPTING for kTCCServiceMicrophone and shows the prompt. The app records no audio and
// writes nothing; the answer to the request is not used.
#import <AVFoundation/AVFoundation.h>
#import <AppKit/AppKit.h>

static const int64_t kLifetimeSeconds = 20;

int main(void) {
    @autoreleasepool {
        // An NSApplication checks the process in with LaunchServices and the window server, as the apps that
        // lost their prompts are when they ask. LSUIElement keeps it out of the Dock.
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) {
            (void)granted;
        }];
        // A fixed lifetime, not the answer: the prompt may stay unanswered, and the run's reading is in
        // tccd's log either way.
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, kLifetimeSeconds * NSEC_PER_SEC), dispatch_get_main_queue(),
                       ^{
                           exit(0);
                       });
        [NSApp run];
    }
    return 0;
}
