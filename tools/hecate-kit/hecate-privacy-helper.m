// The installed Hecate privacy helper performs one bounded Local Network alert activation and captures only
// UserNotificationCenter pixels. It never requests Accessibility or Screen Recording permission: the run must
// establish those identities before invoking it. Its self-test exercises the same invariant selector as live use.
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static NSString *const kNotificationBundle = @"com.apple.UserNotificationCenter";
static NSString *const kScreenshotRoot = @"/Users/Shared/bigsurf-hecate/";

typedef NS_ENUM(NSInteger, SelectionCode) {
    SelectionReady = 0,
    SelectionLocked,
    SelectionSecureInput,
    SelectionWrongProcess,
    SelectionWrongAlert,
    SelectionWrongWindowCount,
    SelectionWrongButtonCount,
    SelectionMissingFrame,
};

typedef struct {
    bool locked;
    bool secureInput;
    bool processMatches;
    bool alertMatches;
    unsigned matchingWindows;
    unsigned allowButtons;
    bool windowFrameValid;
    bool buttonFrameValid;
    bool buttonInsideWindow;
} SelectionInput;

// The live AX path and --self-test both pass through this selector. An event is eligible only when every fact
// identifies one button inside one Hecate Local Network alert in an unlocked, non-secure console session.
static SelectionCode selectAlert(SelectionInput input) {
    if (input.locked) return SelectionLocked;
    if (input.secureInput) return SelectionSecureInput;
    if (!input.processMatches) return SelectionWrongProcess;
    if (!input.alertMatches) return SelectionWrongAlert;
    if (input.matchingWindows != 1) return SelectionWrongWindowCount;
    if (input.allowButtons != 1) return SelectionWrongButtonCount;
    if (!input.windowFrameValid || !input.buttonFrameValid || !input.buttonInsideWindow) return SelectionMissingFrame;
    return SelectionReady;
}

static const char *selectionName(SelectionCode code) {
    switch (code) {
        case SelectionReady: return "ready";
        case SelectionLocked: return "locked-session";
        case SelectionSecureInput: return "secure-input";
        case SelectionWrongProcess: return "wrong-process";
        case SelectionWrongAlert: return "wrong-alert";
        case SelectionWrongWindowCount: return "wrong-window-count";
        case SelectionWrongButtonCount: return "wrong-button-count";
        case SelectionMissingFrame: return "missing-or-outside-frame";
    }
    return "unknown";
}

static int selfTest(void) {
    SelectionInput good = {false, false, true, true, 1, 1, true, true, true};
    struct {
        const char *name;
        SelectionInput input;
        SelectionCode want;
    } cases[] = {
        {"ready", good, SelectionReady},
        {"locked", (SelectionInput){true, false, true, true, 1, 1, true, true, true}, SelectionLocked},
        {"secure-input", (SelectionInput){false, true, true, true, 1, 1, true, true, true}, SelectionSecureInput},
        {"wrong-process", (SelectionInput){false, false, false, true, 1, 1, true, true, true}, SelectionWrongProcess},
        {"wrong-title", (SelectionInput){false, false, true, false, 1, 1, true, true, true}, SelectionWrongAlert},
        {"no-window", (SelectionInput){false, false, true, true, 0, 1, true, true, true}, SelectionWrongWindowCount},
        {"two-windows", (SelectionInput){false, false, true, true, 2, 1, true, true, true}, SelectionWrongWindowCount},
        {"no-button", (SelectionInput){false, false, true, true, 1, 0, true, true, true}, SelectionWrongButtonCount},
        {"two-buttons", (SelectionInput){false, false, true, true, 1, 2, true, true, true}, SelectionWrongButtonCount},
        {"no-frame", (SelectionInput){false, false, true, true, 1, 1, true, false, false}, SelectionMissingFrame},
        {"outside-frame", (SelectionInput){false, false, true, true, 1, 1, true, true, false}, SelectionMissingFrame},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        SelectionCode got = selectAlert(cases[i].input);
        if (got != cases[i].want) {
            fprintf(stderr, "self-test %s: got %s want %s\n", cases[i].name, selectionName(got), selectionName(cases[i].want));
            return 1;
        }
    }
    puts("hecate-privacy-helper self-test ok: 11 cases");
    return 0;
}

static id copyAXValue(AXUIElementRef element, CFStringRef attribute) {
    CFTypeRef value = NULL;
    if (AXUIElementCopyAttributeValue(element, attribute, &value) != kAXErrorSuccess) return nil;
    return CFBridgingRelease(value);
}

static NSString *copyAXString(AXUIElementRef element, CFStringRef attribute) {
    id value = copyAXValue(element, attribute);
    return [value isKindOfClass:[NSString class]] ? value : nil;
}

static bool copyAXFrame(AXUIElementRef element, CGRect *frame) {
    id positionObject = copyAXValue(element, kAXPositionAttribute);
    id sizeObject = copyAXValue(element, kAXSizeAttribute);
    if (!positionObject || !sizeObject || CFGetTypeID((__bridge CFTypeRef)positionObject) != AXValueGetTypeID() ||
        CFGetTypeID((__bridge CFTypeRef)sizeObject) != AXValueGetTypeID()) return false;
    CGPoint position;
    CGSize size;
    if (!AXValueGetValue((__bridge AXValueRef)positionObject, kAXValueCGPointType, &position) ||
        !AXValueGetValue((__bridge AXValueRef)sizeObject, kAXValueCGSizeType, &size) ||
        size.width <= 0 || size.height <= 0) return false;
    *frame = (CGRect){position, size};
    return true;
}

static void collectAX(AXUIElementRef element, NSMutableArray<NSString *> *texts,
                      NSMutableArray *buttons, unsigned depth) {
    if (depth > 12) return;
    NSString *role = copyAXString(element, kAXRoleAttribute);
    for (NSString *attribute in @[(__bridge NSString *)kAXTitleAttribute,
                                  (__bridge NSString *)kAXDescriptionAttribute,
                                  (__bridge NSString *)kAXValueAttribute]) {
        NSString *text = copyAXString(element, (__bridge CFStringRef)attribute);
        if (text.length) [texts addObject:text];
    }
    if ([role isEqualToString:(__bridge NSString *)kAXButtonRole]) [buttons addObject:(__bridge id)element];
    id children = copyAXValue(element, kAXChildrenAttribute);
    if (![children isKindOfClass:[NSArray class]]) return;
    for (id child in children) collectAX((__bridge AXUIElementRef)child, texts, buttons, depth + 1);
}

static bool containsAlertIdentity(NSArray<NSString *> *texts) {
    NSString *joined = [[texts componentsJoinedByString:@" "] lowercaseString];
    bool localNetwork = [joined containsString:@"local network"];
    bool hecate = [joined containsString:@"sunshine"] || [joined containsString:@"hecate"];
    return localNetwork && hecate;
}

static bool isAllowButton(AXUIElementRef button) {
    for (NSString *attribute in @[(__bridge NSString *)kAXTitleAttribute,
                                  (__bridge NSString *)kAXDescriptionAttribute,
                                  (__bridge NSString *)kAXValueAttribute]) {
        NSString *text = copyAXString(button, (__bridge CFStringRef)attribute);
        if ([[text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] isEqualToString:@"Allow"]) return true;
    }
    return false;
}

static bool supportsPress(AXUIElementRef button) {
    CFArrayRef names = NULL;
    if (AXUIElementCopyActionNames(button, &names) != kAXErrorSuccess || !names) return false;
    bool found = CFArrayContainsValue(names, CFRangeMake(0, CFArrayGetCount(names)), kAXPressAction);
    CFRelease(names);
    return found;
}

static bool sessionLocked(void) {
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    if (!session) return true;
    if (![session[(__bridge NSString *)kCGSessionOnConsoleKey] boolValue] ||
        ![session[(__bridge NSString *)kCGSessionLoginDoneKey] boolValue]) return true;
    return [session[@"CGSSessionScreenIsLocked"] boolValue];
}

static bool rectInside(CGRect inner, CGRect outer) {
    return !CGRectIsEmpty(inner) && !CGRectIsEmpty(outer) && CGRectContainsRect(CGRectInset(outer, -1, -1), inner);
}

static bool closeFrame(CGRect a, CGRect b) {
    CGRect overlap = CGRectIntersection(a, b);
    double area = b.size.width * b.size.height;
    return !CGRectIsNull(overlap) && area > 0 && overlap.size.width * overlap.size.height >= area * 0.8;
}

static bool writeJPEG(CGImageRef image, NSString *path) {
    NSURL *url = [NSURL fileURLWithPath:path];
    CGImageDestinationRef destination = CGImageDestinationCreateWithURL((__bridge CFURLRef)url,
        (__bridge CFStringRef)UTTypeJPEG.identifier, 1, NULL);
    if (!destination) return false;
    NSDictionary *properties = @{(__bridge NSString *)kCGImageDestinationLossyCompressionQuality: @0.45};
    CGImageDestinationAddImage(destination, image, (__bridge CFDictionaryRef)properties);
    bool ok = CGImageDestinationFinalize(destination);
    CFRelease(destination);
    return ok;
}

// ScreenCaptureKit receives a filter containing only UserNotificationCenter. If AXPress dismisses the alert,
// the same cropped region contains no pixels from underlying applications, rather than exposing the desktop.
static bool captureAlert(CGRect alertFrame, pid_t pid, NSString *output, NSString **errorText) {
    NSString *standard = output.stringByStandardizingPath;
    if (![standard hasPrefix:kScreenshotRoot] || ![[standard pathExtension] isEqualToString:@"jpg"]) {
        *errorText = @"screenshot path must be a .jpg under /Users/Shared/bigsurf-hecate";
        return false;
    }
    dispatch_semaphore_t contentReady = dispatch_semaphore_create(0);
    __block SCShareableContent *content = nil;
    __block NSError *contentError = nil;
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:YES
        completionHandler:^(SCShareableContent *value, NSError *error) {
            content = value;
            contentError = error;
            dispatch_semaphore_signal(contentReady);
        }];
    if (dispatch_semaphore_wait(contentReady, dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC)) || !content) {
        *errorText = contentError.localizedDescription ?: @"timed out enumerating shareable content";
        return false;
    }
    SCRunningApplication *application = nil;
    for (SCRunningApplication *candidate in content.applications) {
        if (![candidate.bundleIdentifier isEqualToString:kNotificationBundle] || (pid >= 0 && candidate.processID != pid)) continue;
        if (application) {
            *errorText = @"multiple UserNotificationCenter processes are shareable";
            return false;
        }
        application = candidate;
    }
    if (!application) {
        *errorText = @"UserNotificationCenter is not shareable";
        return false;
    }
    pid = application.processID;
    SCWindow *alertWindow = nil;
    for (SCWindow *candidate in content.windows) {
        if (candidate.owningApplication.processID != pid) continue;
        bool matches = CGRectIsNull(alertFrame) || closeFrame(candidate.frame, alertFrame);
        if (!matches) continue;
        if (alertWindow) {
            *errorText = CGRectIsNull(alertFrame) ? @"multiple UserNotificationCenter windows are visible" :
                @"multiple UserNotificationCenter windows overlap the alert frame";
            return false;
        }
        alertWindow = candidate;
    }
    if (CGRectIsNull(alertFrame)) {
        if (!alertWindow) {
            *errorText = @"no UserNotificationCenter window is visible";
            return false;
        }
        alertFrame = alertWindow.frame;
    }
    SCDisplay *display = nil;
    CGPoint center = CGPointMake(CGRectGetMidX(alertFrame), CGRectGetMidY(alertFrame));
    for (SCDisplay *candidate in content.displays) {
        if (CGRectContainsPoint(candidate.frame, center)) { display = candidate; break; }
    }
    if (!display) {
        *errorText = @"the alert frame is outside the shareable displays";
        return false;
    }
    SCContentFilter *filter = alertWindow ? [[SCContentFilter alloc] initWithDesktopIndependentWindow:alertWindow] :
        [[SCContentFilter alloc] initWithDisplay:display includingApplications:@[application] exceptingWindows:@[]];
    SCStreamConfiguration *configuration = [SCStreamConfiguration new];
    CGFloat scale = MAX(filter.pointPixelScale, 1.0);
    CGFloat width = MIN(alertFrame.size.width * scale, 720.0);
    CGFloat height = MAX(1.0, width * alertFrame.size.height / alertFrame.size.width);
    configuration.width = (size_t)llround(width);
    configuration.height = (size_t)llround(height);
    configuration.showsCursor = NO;
    configuration.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    if (!alertWindow) {
        configuration.sourceRect = CGRectMake(alertFrame.origin.x - display.frame.origin.x,
                                              alertFrame.origin.y - display.frame.origin.y,
                                              alertFrame.size.width, alertFrame.size.height);
    }
    dispatch_semaphore_t imageReady = dispatch_semaphore_create(0);
    __block CGImageRef image = NULL;
    __block NSError *imageError = nil;
    [SCScreenshotManager captureImageWithFilter:filter configuration:configuration
        completionHandler:^(CGImageRef value, NSError *error) {
            if (value) image = CGImageRetain(value);
            imageError = error;
            dispatch_semaphore_signal(imageReady);
        }];
    if (dispatch_semaphore_wait(imageReady, dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC)) || !image) {
        *errorText = imageError.localizedDescription ?: @"timed out capturing alert pixels";
        return false;
    }
    bool ok = writeJPEG(image, standard);
    CGImageRelease(image);
    if (!ok) {
        *errorText = @"failed to write JPEG";
        return false;
    }
    NSDictionary *attributes = [[NSFileManager defaultManager] attributesOfItemAtPath:standard error:nil];
    unsigned long long bytes = [attributes fileSize];
    if (bytes > 150 * 1024) {
        [[NSFileManager defaultManager] removeItemAtPath:standard error:nil];
        *errorText = [NSString stringWithFormat:@"screenshot is %llu bytes, over the 150 KiB limit", bytes];
        return false;
    }
    printf("screenshot=%s bytes=%llu\n", standard.fileSystemRepresentation, bytes);
    return true;
}

static void captureDiagnostic(CGRect frame, pid_t pid, NSString *path) {
    NSString *error = nil;
    if (!captureAlert(frame, pid, path, &error)) fprintf(stderr, "screenshot failed: %s\n", error.UTF8String);
}

static int attemptAllow(NSString *screenshotPath) {
    bool locked = sessionLocked();
    bool secure = IsSecureEventInputEnabled();
    NSArray<NSRunningApplication *> *processes = [NSRunningApplication runningApplicationsWithBundleIdentifier:kNotificationBundle];
    bool processMatches = processes.count == 1;
    pid_t pid = processMatches ? processes.firstObject.processIdentifier : -1;
    bool trusted = AXIsProcessTrusted();
    if (!trusted) {
        printf("automation=none reason=accessibility-not-trusted locked=%d secure-input=%d\n", locked, secure);
        if (!locked && !secure && processMatches) captureDiagnostic(CGRectNull, pid, screenshotPath);
        return 4;
    }
    AXUIElementRef application = processMatches ? AXUIElementCreateApplication(pid) : NULL;
    id windowsObject = application ? copyAXValue(application, kAXWindowsAttribute) : nil;
    NSArray *windows = [windowsObject isKindOfClass:[NSArray class]] ? windowsObject : @[];
    AXUIElementRef allowButton = NULL;
    CGRect windowFrame = CGRectNull;
    CGRect buttonFrame = CGRectNull;
    unsigned matchingWindows = 0;
    unsigned allowButtons = 0;
    for (id windowObject in windows) {
        AXUIElementRef window = (__bridge AXUIElementRef)windowObject;
        NSMutableArray<NSString *> *texts = [NSMutableArray array];
        NSMutableArray *buttons = [NSMutableArray array];
        collectAX(window, texts, buttons, 0);
        if (!containsAlertIdentity(texts)) continue;
        matchingWindows++;
        copyAXFrame(window, &windowFrame);
        for (id buttonObject in buttons) {
            AXUIElementRef button = (__bridge AXUIElementRef)buttonObject;
            if (!isAllowButton(button)) continue;
            allowButtons++;
            allowButton = button;
            copyAXFrame(button, &buttonFrame);
        }
    }
    SelectionInput input = {
        locked, secure, processMatches, matchingWindows > 0, matchingWindows, allowButtons,
        !CGRectIsNull(windowFrame), !CGRectIsNull(buttonFrame), rectInside(buttonFrame, windowFrame)
    };
    SelectionCode selection = selectAlert(input);
    if (application) CFRelease(application);
    if (selection != SelectionReady) {
        printf("automation=none reason=%s windows=%u allow-buttons=%u\n",
               selectionName(selection), matchingWindows, allowButtons);
        if (!locked && !secure && processMatches) captureDiagnostic(CGRectNull, pid, screenshotPath);
        return 5;
    }
    bool pressAvailable = supportsPress(allowButton);
    const char *method = "none";
    if (pressAvailable) {
        AXError error = AXUIElementPerformAction(allowButton, kAXPressAction);
        if (error == kAXErrorSuccess) method = "axpress";
        else if (error != kAXErrorActionUnsupported) {
            printf("automation=none reason=axpress-failed ax-error=%d\n", error);
            captureDiagnostic(windowFrame, pid, screenshotPath);
            return 6;
        }
    }
    if (!strcmp(method, "none")) {
        if (!CGPreflightPostEventAccess()) {
            puts("automation=none reason=event-posting-not-trusted");
            captureDiagnostic(windowFrame, pid, screenshotPath);
            return 7;
        }
        CGPoint point = CGPointMake(CGRectGetMidX(buttonFrame), CGRectGetMidY(buttonFrame));
        CGEventRef down = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseDown, point, kCGMouseButtonLeft);
        CGEventRef up = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseUp, point, kCGMouseButtonLeft);
        if (!down || !up) {
            if (down) CFRelease(down);
            if (up) CFRelease(up);
            puts("automation=none reason=event-creation-failed");
            captureDiagnostic(windowFrame, pid, screenshotPath);
            return 8;
        }
        CGEventPost(kCGHIDEventTap, down);
        CGEventPost(kCGHIDEventTap, up);
        CFRelease(down);
        CFRelease(up);
        method = "cgevent-one-click";
    }
    printf("automation=%s windows=1 allow-buttons=1 frame=%.0f,%.0f,%.0f,%.0f\n",
           method, buttonFrame.origin.x, buttonFrame.origin.y, buttonFrame.size.width, buttonFrame.size.height);
    usleep(300000);
    NSString *error = nil;
    if (!captureAlert(windowFrame, pid, screenshotPath, &error)) {
        fprintf(stderr, "screenshot failed: %s\n", error.UTF8String);
        return 9;
    }
    return 0;
}

static void usage(const char *name) {
    fprintf(stderr, "usage: %s --self-test | --attempt-local-network-allow --screenshot /Users/Shared/bigsurf-hecate/FILE.jpg\n", name);
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--self-test")) return selfTest();
        if (argc == 4 && !strcmp(argv[1], "--attempt-local-network-allow") && !strcmp(argv[2], "--screenshot")) {
            return attemptAllow([NSString stringWithUTF8String:argv[3]]);
        }
        usage(argv[0]);
        return 2;
    }
}
