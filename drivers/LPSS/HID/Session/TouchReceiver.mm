// SPDX-License-Identifier: BSD-3-Clause
// Focused-window AppKit receiver only. This does not inject or post events.
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>
#include <fcntl.h>
#include <unistd.h>

static constexpr NSUInteger kMaximumEvents = 100000;
static constexpr NSUInteger kMaximumTouchesPerEvent = 16;

static NSTouchTypeMask receiverTouchMask(void) { return (NSTouchTypeMask)(NSTouchTypeMaskDirect | NSTouchTypeMaskIndirect); }
static BOOL isButtonEvent(NSEventType type) {
    return type == NSEventTypeLeftMouseDown || type == NSEventTypeLeftMouseUp || type == NSEventTypeLeftMouseDragged ||
           type == NSEventTypeRightMouseDown || type == NSEventTypeRightMouseUp || type == NSEventTypeRightMouseDragged ||
           type == NSEventTypeOtherMouseDown || type == NSEventTypeOtherMouseUp || type == NSEventTypeOtherMouseDragged;
}
static NSDictionary *eventInputFields(NSEventType type, NSInteger button, NSInteger clicks) {
    BOOL mouse = isButtonEvent(type);
    return @{ @"buttons": @(mouse ? button : 0), @"click_count": @(mouse ? clicks : 0) };
}
static NSString *pointerName(NSPointingDeviceType type) {
    switch (type) {
    case NSPointingDeviceTypePen: return @"pen";
    case NSPointingDeviceTypeEraser: return @"eraser";
    case NSPointingDeviceTypeCursor: return @"cursor";
    default: return @"unknown";
    }
}
// #805 what a pen-capable app reads from each pointer event: the subtype that
// separates tablet delivery from plain mouse delivery, pressure, tilt, the
// tablet device ID and, on proximity, the pointer type. Read only for the event
// types AppKit defines these accessors on.
static NSDictionary *penFields(NSEvent *event) {
    NSEventType type = event.type;
    BOOL mouse = isButtonEvent(type) || type == NSEventTypeMouseMoved;
    if (!mouse && type != NSEventTypeTabletPoint && type != NSEventTypeTabletProximity) return @{};
    NSEventSubtype subtype = type == NSEventTypeTabletPoint ? NSEventSubtypeTabletPoint :
                             type == NSEventTypeTabletProximity ? NSEventSubtypeTabletProximity : event.subtype;
    NSMutableDictionary *d = [NSMutableDictionary dictionary];
    d[@"subtype"] = subtype == NSEventSubtypeTabletPoint ? @"tablet_point" : subtype == NSEventSubtypeTabletProximity ? @"tablet_proximity" :
                    subtype == NSEventSubtypeTouch ? @"touch" : @"mouse";
    if (type != NSEventTypeTabletProximity) d[@"pressure"] = @(event.pressure);
    if (subtype == NSEventSubtypeTabletPoint) {
        d[@"tablet_pressure"] = @(CGEventGetDoubleValueField(event.CGEvent, kCGTabletEventPointPressure));
        d[@"tilt_x"] = @(event.tilt.x); d[@"tilt_y"] = @(event.tilt.y);
        d[@"device_id"] = @(event.deviceID); d[@"absolute_x"] = @(event.absoluteX); d[@"absolute_y"] = @(event.absoluteY);
        d[@"tablet_buttons"] = @(event.buttonMask);
    } else if (subtype == NSEventSubtypeTabletProximity) {
        d[@"pointer_type"] = pointerName(event.pointingDeviceType); d[@"entering"] = @(event.enteringProximity);
        d[@"vendor_pointer_type"] = @(event.vendorPointingDeviceType); d[@"device_id"] = @(event.deviceID);
        d[@"capability_mask"] = @(event.capabilityMask);
    }
    return d;
}
// #805 the ink the receiver draws from the strokes it receives: a tablet stroke's
// width follows pressure, a plain mouse stroke is a thin constant line (so the
// two deliveries look different at a glance), and the eraser end removes the
// strokes it touches.
struct InkPoint { double x, y, pressure; };
struct InkStroke { bool tablet; std::vector<InkPoint> points; };
static double inkWidth(double pressure, bool tablet) { return tablet ? 1.0 + 11.0 * std::min(1.0, std::max(0.0, pressure)) : 1.5; }
struct Ink {
    static constexpr size_t kMaximumPoints = 200000;
    std::vector<InkStroke> strokes;
    size_t points = 0;
    uint64_t erased = 0;
    bool active = false, erasing = false;
    void begin(double x, double y, double pressure, bool tablet, bool eraser) {
        active = true; erasing = eraser;
        if (eraser) { erase(x, y); return; }
        if (points >= kMaximumPoints) { active = false; return; }
        strokes.push_back({tablet, {{x, y, pressure}}}); ++points;
    }
    void extend(double x, double y, double pressure) {
        if (!active) return;
        if (erasing) { erase(x, y); return; }
        if (points >= kMaximumPoints || strokes.empty()) return;
        strokes.back().points.push_back({x, y, pressure}); ++points;
    }
    void end() { active = erasing = false; }
    size_t erase(double x, double y, double radius = 10) {
        size_t before = strokes.size();
        strokes.erase(std::remove_if(strokes.begin(), strokes.end(), [&](const InkStroke &s) {
            for (const auto &p : s.points) if ((p.x - x) * (p.x - x) + (p.y - y) * (p.y - y) <= radius * radius) return true;
            return false;
        }), strokes.end());
        points = 0; for (const auto &s : strokes) points += s.points.size();
        erased += before - strokes.size(); return before - strokes.size();
    }
    void clear() { strokes.clear(); points = 0; active = erasing = false; }
};
static NSDictionary *touchCoordinateFields(BOOL direct, NSPoint current, NSPoint previous, NSPoint normalized) {
    if (direct) return @{ @"x": @(current.x), @"y": @(current.y),
        @"previous_x": @(previous.x), @"previous_y": @(previous.y), @"coordinate_space": @"view" };
    // NSTouch does not supply a previous normalized position; do not invent one.
    return @{ @"x": @(normalized.x), @"y": @(normalized.y), @"coordinate_space": @"normalized_device" };
}

@interface TouchReceiverView : NSView
@property(nonatomic, strong) id logger;
@property(nonatomic) CGFloat canvasScale;
@property(nonatomic) CGFloat canvasRotation;
@property(nonatomic, strong) NSArray<NSDictionary *> *lastTouchMarkers;
@property(nonatomic) NSPoint dragOrigin;
@property(nonatomic) BOOL draggingTarget;
@property(nonatomic) uint64_t nextTouchToken;
@property(nonatomic, strong) NSMutableArray<NSDictionary *> *touchIdentityTokens;
@property(nonatomic, copy) NSString *pointerType;
- (void)emit:(NSString *)type event:(NSEvent *)event extra:(NSDictionary *)extra;
@end
@interface ReceiverScrollView : NSScrollView
@end
@interface EventLogger : NSObject
@property(nonatomic) uint64_t sequence;
@property(nonatomic) NSUInteger written;
@property(nonatomic) FILE *stream;
@property(nonatomic) BOOL ownsStream;
@property(nonatomic) BOOL stopped;
- (instancetype)initWithPath:(NSString *)path;
- (instancetype)initWithTestStream:(FILE *)stream;
- (void)record:(NSString *)type fields:(NSDictionary *)fields;
@end

@implementation EventLogger
- (instancetype)initWithPath:(NSString *)path {
    if (!(self = [super init])) return nil;
    if (path.length) {
        int fd = open(path.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 0) return nil;
        _stream = fdopen(fd, "w");
        if (!_stream) { close(fd); return nil; }
        _ownsStream = YES;
    } else _stream = stdout;
    setvbuf(_stream, nullptr, _IOFBF, 4096);
    return self;
}
- (instancetype)initWithTestStream:(FILE *)stream {
    if (!(self = [super init])) return nil;
    _stream = stream;
    return self;
}
- (void)record:(NSString *)type fields:(NSDictionary *)fields {
    if (_stopped || !_stream) return;
    if (_written >= kMaximumEvents) {
        _stopped = YES;
        NSDictionary *limit = @{ @"timestamp": @([[NSDate date] timeIntervalSince1970]), @"sequence": @(++_sequence),
                                  @"type": @"logger_limit", @"event_limit": @(kMaximumEvents) };
        NSData *data = [NSJSONSerialization dataWithJSONObject:limit options:NSJSONWritingFragmentsAllowed error:nil];
        if (data) { fwrite(data.bytes, 1, data.length, _stream); fputc('\n', _stream); fflush(_stream); }
        return;
    }
    NSMutableDictionary *line = [@{ @"timestamp": @([[NSDate date] timeIntervalSince1970]),
                                    @"sequence": @(++_sequence), @"type": type ?: @"unknown" } mutableCopy];
    if (fields) [line addEntriesFromDictionary:fields];
    NSData *data = [NSJSONSerialization dataWithJSONObject:line options:NSJSONWritingFragmentsAllowed error:nil];
    if (!data || data.length > 8192) return;
    fwrite(data.bytes, 1, data.length, _stream); fputc('\n', _stream); fflush(_stream); ++_written;
}
- (void)dealloc { if (_ownsStream && _stream) fclose(_stream); }
@end

static NSString *phaseName(NSEventPhase phase) {
    NSMutableArray *names = [NSMutableArray array];
    if (phase & NSEventPhaseBegan) [names addObject:@"began"];
    if (phase & NSEventPhaseStationary) [names addObject:@"stationary"];
    if (phase & NSEventPhaseChanged) [names addObject:@"changed"];
    if (phase & NSEventPhaseEnded) [names addObject:@"ended"];
    if (phase & NSEventPhaseCancelled) [names addObject:@"cancelled"];
    if (phase & NSEventPhaseMayBegin) [names addObject:@"may_begin"];
    return names.count ? [names componentsJoinedByString:@"|"] : @"none";
}

@implementation ReceiverScrollView
- (void)scrollWheel:(NSEvent *)e {
    TouchReceiverView *doc = (TouchReceiverView *)self.documentView;
    [doc emit:@"scroll_wheel" event:e extra:@{ @"scroll_x": @(e.scrollingDeltaX), @"scroll_y": @(e.scrollingDeltaY),
       @"precise": @(e.hasPreciseScrollingDeltas), @"phase": phaseName(e.phase), @"momentum_phase": phaseName(e.momentumPhase), @"scroll_view": @YES }];
    [super scrollWheel:e];
}
@end

@implementation TouchReceiverView {
    Ink _ink;
}
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsTouchEvents { return YES; }
- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    if ([self respondsToSelector:@selector(setAllowedTouchTypes:)])
        [self setAllowedTouchTypes:receiverTouchMask()];
    if ([self respondsToSelector:@selector(setWantsRestingTouches:)]) self.wantsRestingTouches = YES;
    [self.window makeFirstResponder:self];
}
- (void)emit:(NSString *)type event:(NSEvent *)event extra:(NSDictionary *)extra {
    NSPoint p = event ? [self convertPoint:event.locationInWindow fromView:nil] : NSZeroPoint;
    NSMutableDictionary *d = [@{ @"x": @(p.x), @"y": @(p.y), @"modifier_flags": @(event ? (uint64_t)event.modifierFlags : 0) } mutableCopy];
    if (event) {
        d[@"event_timestamp"] = @(event.timestamp);
        d[@"event_type_code"] = @(event.type);
        BOOL mouseType = event.type == NSEventTypeLeftMouseDown || event.type == NSEventTypeLeftMouseUp || event.type == NSEventTypeLeftMouseDragged ||
                         event.type == NSEventTypeRightMouseDown || event.type == NSEventTypeRightMouseUp || event.type == NSEventTypeRightMouseDragged ||
                         event.type == NSEventTypeOtherMouseDown || event.type == NSEventTypeOtherMouseUp || event.type == NSEventTypeOtherMouseDragged;
        [d addEntriesFromDictionary:eventInputFields(event.type, mouseType ? event.buttonNumber : 0, mouseType ? event.clickCount : 0)];
        NSDictionary *pen = penFields(event);
        [d addEntriesFromDictionary:pen];
        if ([pen[@"subtype"] isEqual:@"tablet_proximity"]) self.pointerType = [pen[@"entering"] boolValue] ? pen[@"pointer_type"] : @"none";
        else if ([pen[@"subtype"] isEqual:@"tablet_point"]) d[@"pointer_type"] = self.pointerType ?: @"unknown";
    } else { d[@"buttons"] = @0; d[@"click_count"] = @0; }
    if (extra) [d addEntriesFromDictionary:extra];
    [(EventLogger *)self.logger record:type fields:d];
}
// Ink from a left-button stroke; returns the fields the record adds.
- (NSDictionary *)ink:(NSEvent *)e begin:(BOOL)begin {
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    BOOL tablet = e.subtype == NSEventSubtypeTabletPoint;
    BOOL eraser = tablet && [self.pointerType isEqual:@"eraser"];
    double pressure = tablet ? e.pressure : 1.0;
    uint64_t erasedBefore = _ink.erased;
    if (begin) _ink.begin(p.x, p.y, pressure, tablet, eraser); else _ink.extend(p.x, p.y, pressure);
    [self setNeedsDisplay:YES];
    if (_ink.erasing) return @{ @"ink": @"erase", @"ink_erased": @(_ink.erased - erasedBefore) };
    return @{ @"ink": tablet ? @"tablet" : @"mouse", @"ink_width": @(inkWidth(pressure, tablet)) };
}
- (void)mouseDown:(NSEvent *)e {
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    NSRect dragRect = NSMakeRect(self.dragOrigin.x, self.dragOrigin.y, 180, 55);
    self.draggingTarget = NSPointInRect(p, dragRect);
    NSMutableDictionary *extra = [@{ @"drag_target_grabbed": @(self.draggingTarget) } mutableCopy];
    if (!self.draggingTarget) [extra addEntriesFromDictionary:[self ink:e begin:YES]];
    [self emit:@"mouse_down" event:e extra:extra];
}
- (void)mouseUp:(NSEvent *)e { self.draggingTarget = NO; _ink.end(); [self emit:@"mouse_up" event:e extra:nil]; }
- (void)otherMouseDown:(NSEvent *)e { [self emit:@"other_mouse_down" event:e extra:nil]; }
- (void)otherMouseUp:(NSEvent *)e { [self emit:@"other_mouse_up" event:e extra:nil]; }
- (void)otherMouseDragged:(NSEvent *)e { [self emit:@"other_mouse_dragged" event:e extra:nil]; }
- (void)tabletProximity:(NSEvent *)e { [self emit:@"tablet_proximity" event:e extra:nil]; }
- (void)tabletPoint:(NSEvent *)e { [self emit:@"tablet_point" event:e extra:nil]; }
- (void)rightMouseDown:(NSEvent *)e { [self emit:@"right_mouse_down" event:e extra:nil]; }
- (void)rightMouseUp:(NSEvent *)e { [self emit:@"right_mouse_up" event:e extra:nil]; }
- (void)mouseMoved:(NSEvent *)e { [self emit:@"mouse_moved" event:e extra:nil]; }
- (void)mouseDragged:(NSEvent *)e {
    if (self.draggingTarget) {
        NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
        self.dragOrigin = NSMakePoint(MIN(MAX(0, p.x - 90), self.bounds.size.width - 180), MIN(MAX(0, p.y - 27.5), self.bounds.size.height - 55));
        [self setNeedsDisplay:YES];
    }
    NSMutableDictionary *extra = [@{ @"drag_target_moving": @(self.draggingTarget), @"drag_x": @(self.dragOrigin.x), @"drag_y": @(self.dragOrigin.y) } mutableCopy];
    if (!self.draggingTarget) [extra addEntriesFromDictionary:[self ink:e begin:NO]];
    [self emit:@"mouse_dragged" event:e extra:extra];
}
- (void)rightMouseDragged:(NSEvent *)e { [self emit:@"right_mouse_dragged" event:e extra:nil]; }
- (void)magnifyWithEvent:(NSEvent *)e {
    self.canvasScale = MAX(0.25, MIN(4.0, (self.canvasScale ?: 1.0) * (1.0 + e.magnification)));
    [self emit:@"magnify" event:e extra:@{ @"magnification": @(e.magnification), @"canvas_scale": @(self.canvasScale), @"phase": phaseName(e.phase) }]; [self setNeedsDisplay:YES];
}
- (void)rotateWithEvent:(NSEvent *)e {
    self.canvasRotation += e.rotation;
    [self emit:@"rotate" event:e extra:@{ @"rotation_degrees": @(e.rotation), @"canvas_rotation": @(self.canvasRotation), @"phase": phaseName(e.phase) }]; [self setNeedsDisplay:YES];
}
- (void)swipeWithEvent:(NSEvent *)e { [self emit:@"swipe" event:e extra:@{ @"delta_x": @(e.deltaX), @"delta_y": @(e.deltaY), @"phase": phaseName(e.phase) }]; }
- (uint64_t)tokenForIdentity:(id)identity create:(BOOL)create {
    if (!self.touchIdentityTokens) self.touchIdentityTokens = [NSMutableArray array];
    for (NSDictionary *entry in self.touchIdentityTokens) if ([entry[@"identity"] isEqual:identity]) return [entry[@"token"] unsignedLongLongValue];
    if (!create || !identity || self.touchIdentityTokens.count >= kMaximumTouchesPerEvent || self.nextTouchToken == UINT64_MAX) return 0;
    uint64_t token = ++self.nextTouchToken;
    [self.touchIdentityTokens addObject:@{ @"identity": identity, @"token": @(token) }]; return token;
}
- (void)recordTouches:(NSEvent *)event phase:(NSString *)phase {
    NSMutableArray *touches = [NSMutableArray array], *ended = [NSMutableArray array];
    NSSet<NSTouch *> *set = [event touchesMatchingPhase:NSTouchPhaseAny inView:self];
    for (NSTouch *t in set) {
        if (t.phase == NSTouchPhaseEnded || t.phase == NSTouchPhaseCancelled) [ended addObject:t.identity];
        if (touches.count >= kMaximumTouchesPerEvent) continue;
        BOOL direct = t.type == NSTouchTypeDirect;
        NSPoint current = direct ? [t locationInView:self] : NSZeroPoint;
        NSPoint previous = direct ? [t previousLocationInView:self] : NSZeroPoint;
        NSDictionary *coords = touchCoordinateFields(direct, current, previous, direct ? NSZeroPoint : t.normalizedPosition);
        NSMutableDictionary *item = [@{ @"identity": @([self tokenForIdentity:t.identity create:(t.phase != NSTouchPhaseEnded && t.phase != NSTouchPhaseCancelled)]),
          @"kind": (direct ? @"direct" : (t.type == NSTouchTypeIndirect ? @"indirect" : @"unknown")),
          @"phase": (t.phase == NSTouchPhaseBegan ? @"began" : t.phase == NSTouchPhaseMoved ? @"moved" : t.phase == NSTouchPhaseEnded ? @"ended" : t.phase == NSTouchPhaseCancelled ? @"cancelled" : @"stationary") } mutableCopy];
        item[@"identity_known"] = @([item[@"identity"] unsignedLongLongValue] != 0);
        [item addEntriesFromDictionary:coords]; [touches addObject:item];
    }
    self.lastTouchMarkers = [touches copy];
    [self emit:[@"touch_" stringByAppendingString:phase] event:event extra:@{ @"touches": touches, @"touch_count": @(set.count), @"truncated": @(set.count > touches.count) }];
    for (id identity in ended) {
        NSIndexSet *remove = [self.touchIdentityTokens indexesOfObjectsPassingTest:^BOOL(NSDictionary *entry, NSUInteger, BOOL *) { return [entry[@"identity"] isEqual:identity]; }];
        [self.touchIdentityTokens removeObjectsAtIndexes:remove];
    }
    [self setNeedsDisplay:YES];
}
- (void)touchesBeganWithEvent:(NSEvent *)e { [self recordTouches:e phase:@"began"]; }
- (void)touchesMovedWithEvent:(NSEvent *)e { [self recordTouches:e phase:@"moved"]; }
- (void)touchesEndedWithEvent:(NSEvent *)e { [self recordTouches:e phase:@"ended"]; }
- (void)touchesCancelledWithEvent:(NSEvent *)e { [self recordTouches:e phase:@"cancelled"]; }
- (void)keyDown:(NSEvent *)e {
    if (e.keyCode == 51) { _ink.clear(); [(EventLogger *)self.logger record:@"ink_cleared" fields:nil]; [self setNeedsDisplay:YES]; return; } // Delete
    if (e.keyCode == 53) { [(EventLogger *)self.logger record:@"quit" fields:nil]; [NSApp terminate:nil]; return; } [super keyDown:e]; }
- (void)drawRect:(NSRect)dirty {
    [[NSColor windowBackgroundColor] setFill]; NSRectFill(dirty);
    NSDictionary *attrs = @{ NSFontAttributeName: [NSFont systemFontOfSize:15], NSForegroundColorAttributeName: NSColor.labelColor };
    [@"Touch Receiver — focused AppKit window only" drawAtPoint:NSMakePoint(24, self.bounds.size.height - 36) withAttributes:attrs];
    [@"Tap / double-tap target" drawAtPoint:NSMakePoint(40, self.bounds.size.height - 85) withAttributes:attrs];
    [@"Drag this target to move it" drawAtPoint:NSMakePoint(330, self.bounds.size.height - 85) withAttributes:attrs];
    [@"Scroll view content — scroll vertically and horizontally" drawAtPoint:NSMakePoint(40, self.bounds.size.height - 135) withAttributes:attrs];
    [@"Canvas — native AppKit magnify / rotate callbacks transform this shape" drawAtPoint:NSMakePoint(40, 440) withAttributes:attrs];
    [@"Only received NSTouch contacts are marked below. Escape quits, Delete clears ink; no key/text logging." drawAtPoint:NSMakePoint(40, 28) withAttributes:attrs];
    [@"Draw anywhere: pen ink width follows pressure; thin grey = plain mouse (no tablet data)." drawAtPoint:NSMakePoint(40, 52) withAttributes:attrs];
    [[NSColor.systemBlueColor colorWithAlphaComponent:0.12] setFill]; NSRectFill(NSMakeRect(28, self.bounds.size.height - 110, 280, 55));
    [[NSColor.systemPurpleColor colorWithAlphaComponent:0.2] setFill]; NSRectFill(NSMakeRect(self.dragOrigin.x, self.dragOrigin.y, 180, 55));
    NSGraphicsContext *gc = NSGraphicsContext.currentContext; [gc saveGraphicsState]; NSPoint center = NSMakePoint(230, 330);
    NSAffineTransform *transform = [NSAffineTransform transform]; [transform translateXBy:center.x yBy:center.y]; [transform rotateByDegrees:self.canvasRotation]; [transform scaleBy:self.canvasScale ?: 1.0]; [transform translateXBy:-center.x yBy:-center.y]; [transform concat];
    [[NSColor.systemTealColor colorWithAlphaComponent:0.22] setFill]; [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(130, 270, 200, 120) xRadius:12 yRadius:12] fill];
    [@"Transformable canvas" drawAtPoint:NSMakePoint(155, 320) withAttributes:attrs]; [gc restoreGraphicsState];
    for (NSDictionary *touch in self.lastTouchMarkers ?: @[]) {
        CGFloat x = [touch[@"x"] doubleValue], y = [touch[@"y"] doubleValue];
        if ([touch[@"coordinate_space"] isEqual:@"normalized_device"]) { x *= self.bounds.size.width; y *= self.bounds.size.height; }
        [[NSColor.systemOrangeColor colorWithAlphaComponent:0.75] setFill]; [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(x-9, y-9, 18, 18)] fill];
    }
    for (const InkStroke &stroke : _ink.strokes) {
        NSColor *color = stroke.tablet ? NSColor.labelColor : NSColor.systemGrayColor;
        [color set];
        if (stroke.points.size() == 1) {
            const InkPoint &p = stroke.points[0]; double w = inkWidth(p.pressure, stroke.tablet);
            [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(p.x - w / 2, p.y - w / 2, w, w)] fill];
            continue;
        }
        for (size_t i = 1; i < stroke.points.size(); ++i) {
            const InkPoint &a = stroke.points[i - 1], &b = stroke.points[i];
            NSBezierPath *segment = [NSBezierPath bezierPath];
            segment.lineWidth = inkWidth((a.pressure + b.pressure) / 2, stroke.tablet); segment.lineCapStyle = NSLineCapStyleRound;
            [segment moveToPoint:NSMakePoint(a.x, a.y)]; [segment lineToPoint:NSMakePoint(b.x, b.y)]; [segment stroke];
        }
    }
}
@end

@interface ReceiverAppDelegate : NSObject <NSWindowDelegate, NSApplicationDelegate>
@property(nonatomic, strong) EventLogger *logger;
@end
@implementation ReceiverAppDelegate
// Terminate on the next main-queue pass, not inside the close: a close pressed through
// Accessibility (surface-gui close-window) must get its AXPress reply before the process exits.
- (void)windowWillClose:(NSNotification *)notification {
    (void)notification; [self.logger record:@"window_closed" fields:nil];
    dispatch_async(dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
}
@end

// #805 pen fields read from NSEvents built as the pen helper posts them, and the ink model.
static int penSelfTest(void) {
    CGEventSourceRef source = CGEventSourceCreate(kCGEventSourceStatePrivate); if (!source) return 20;
    CGEventRef drag = CGEventCreateMouseEvent(source, kCGEventLeftMouseDragged, CGPointMake(10, 10), kCGMouseButtonLeft);
    CGEventSetIntegerValueField(drag, kCGMouseEventSubtype, kCGEventMouseSubtypeTabletPoint);
    CGEventSetIntegerValueField(drag, kCGTabletEventDeviceID, 0x4001);
    CGEventSetDoubleValueField(drag, kCGTabletEventPointPressure, 0.5); CGEventSetDoubleValueField(drag, kCGMouseEventPressure, 0.5);
    CGEventSetDoubleValueField(drag, kCGTabletEventTiltX, 0.25); CGEventSetDoubleValueField(drag, kCGTabletEventTiltY, -0.5);
    NSDictionary *point = penFields([NSEvent eventWithCGEvent:drag]); CFRelease(drag);
    if (![point[@"subtype"] isEqual:@"tablet_point"] || fabs([point[@"pressure"] doubleValue] - 0.5) > 1.0 / 255 ||
        fabs([point[@"tablet_pressure"] doubleValue] - 0.5) > 1e-4 || fabs([point[@"tilt_x"] doubleValue] - 0.25) > 1e-4 ||
        fabs([point[@"tilt_y"] doubleValue] + 0.5) > 1e-4 || [point[@"device_id"] integerValue] != 0x4001) return 21;
    CGEventRef proximity = CGEventCreate(source); CGEventSetType(proximity, kCGEventTabletProximity);
    CGEventSetIntegerValueField(proximity, kCGTabletProximityEventPointerType, 3); // NX_TABLET_POINTER_ERASER
    CGEventSetIntegerValueField(proximity, kCGTabletProximityEventEnterProximity, 1);
    CGEventSetIntegerValueField(proximity, kCGTabletProximityEventVendorPointerType, 0x80a);
    CGEventSetIntegerValueField(proximity, kCGTabletProximityEventDeviceID, 0x4001);
    NSDictionary *near = penFields([NSEvent eventWithCGEvent:proximity]); CFRelease(proximity);
    if (![near[@"subtype"] isEqual:@"tablet_proximity"] || ![near[@"pointer_type"] isEqual:@"eraser"] || ![near[@"entering"] boolValue] ||
        [near[@"vendor_pointer_type"] integerValue] != 0x80a || [near[@"device_id"] integerValue] != 0x4001 || near[@"pressure"]) return 22;
    CGEventRef plain = CGEventCreateMouseEvent(source, kCGEventLeftMouseDragged, CGPointMake(10, 10), kCGMouseButtonLeft);
    NSDictionary *mouse = penFields([NSEvent eventWithCGEvent:plain]); CFRelease(plain);
    if (![mouse[@"subtype"] isEqual:@"mouse"] || mouse[@"tilt_x"] || mouse[@"pointer_type"]) return 23;
    CGEventRef key = CGEventCreateKeyboardEvent(source, 0, true);
    NSDictionary *none = penFields([NSEvent eventWithCGEvent:key]); CFRelease(key); CFRelease(source);
    if (none.count) return 24;
    if (!(inkWidth(0.9, true) > inkWidth(0.2, true)) || inkWidth(0, true) != 1.0 || inkWidth(2, true) != 12.0 ||
        inkWidth(0.2, false) != inkWidth(0.9, false)) return 25;
    Ink ink; ink.begin(0, 0, 0.2, true, false); ink.extend(5, 0, 0.6); ink.extend(10, 0, 0.9); ink.end();
    ink.begin(100, 100, 1, false, false); ink.end();
    ink.extend(50, 50, 1); // no stroke active: ignored
    if (ink.strokes.size() != 2 || ink.points != 4 || !ink.strokes[0].tablet || ink.strokes[1].tablet) return 26;
    ink.begin(300, 300, 0.5, true, true); ink.extend(6, 1, 0.5); ink.end(); // the eraser end crosses the first stroke
    if (ink.strokes.size() != 1 || ink.erased != 1 || ink.points != 1 || ink.strokes[0].tablet) return 27;
    ink.clear(); if (!ink.strokes.empty() || ink.points) return 28;
    return 0;
}
static int selfTest(void) {
    @autoreleasepool {
        if (receiverTouchMask() != (NSTouchTypeMask)(NSTouchTypeMaskDirect | NSTouchTypeMaskIndirect)) return 1;
        NSDictionary *mouse = eventInputFields(NSEventTypeLeftMouseDown, 1, 2);
        NSDictionary *gesture = eventInputFields(NSEventTypeMagnify, 99, 99);
        NSDictionary *direct = touchCoordinateFields(YES, NSMakePoint(12, 34), NSMakePoint(10, 31), NSMakePoint(0.1, 0.2));
        NSDictionary *indirect = touchCoordinateFields(NO, NSMakePoint(12, 34), NSMakePoint(10, 31), NSMakePoint(0.1, 0.2));
        if ([mouse[@"buttons"] integerValue] != 1 || [mouse[@"click_count"] integerValue] != 2 || [gesture[@"buttons"] integerValue] || [gesture[@"click_count"] integerValue] ||
            ![direct[@"coordinate_space"] isEqual:@"view"] || [direct[@"x"] doubleValue] != 12 || [direct[@"previous_y"] doubleValue] != 31 ||
            ![indirect[@"coordinate_space"] isEqual:@"normalized_device"] || [indirect[@"x"] doubleValue] != 0.1 || indirect[@"previous_x"]) return 2;
        FILE *sink = tmpfile(); if (!sink) return 3;
        EventLogger *logger = [[EventLogger alloc] initWithTestStream:sink];
        [logger record:@"self_test" fields:@{ @"buttons": mouse[@"buttons"], @"click_count": mouse[@"click_count"], @"gesture_buttons": gesture[@"buttons"], @"direct_space": direct[@"coordinate_space"], @"indirect_space": indirect[@"coordinate_space"] }];
        if (logger.sequence != 1 || logger.written != 1 || fseek(sink, 0, SEEK_SET) != 0) return 4;
        char line[8192] = {}; size_t n = fread(line, 1, sizeof(line)-1, sink); fclose(sink);
        NSData *data = [NSData dataWithBytes:line length:n]; NSDictionary *record = [NSJSONSerialization JSONObjectWithData:data options:NSJSONReadingFragmentsAllowed error:nil];
        if (![record[@"type"] isEqual:@"self_test"] || [record[@"sequence"] unsignedLongLongValue] != 1 || !record[@"timestamp"] || ![record[@"gesture_buttons"] isEqual:@0]) return 5;
        if (int rc = penSelfTest()) return rc;
        fprintf(stderr, "PASS TouchReceiver production helpers: JSONL sequence/format, direct+indirect touch mask, mouse-only button/click guard, direct/indirect coordinates, "
                        "#805 pen fields (tablet-point pressure/tilt/device, proximity pointer type, plain mouse subtype) and pressure ink; no window or event delivery claim\n");
    }
    return 0;
}
int main(int argc, const char *argv[]) {
    @autoreleasepool {
        NSString *outputPath = nil;
        for (int i = 1; i < argc; ++i) {
            if (!strncmp(argv[i], "-psn_", 5)) continue; // process serial number from a LaunchServices launch
            if (!strcmp(argv[i], "--self-test")) return selfTest();
            if (!strcmp(argv[i], "--output")) {
                if (i + 1 >= argc || argv[i + 1][0] == '\0' || !strcmp(argv[i + 1], "--self-test") || !strcmp(argv[i + 1], "--output")) { fprintf(stderr, "--output requires a new, unused path\n"); return 64; }
                outputPath = [NSString stringWithUTF8String:argv[++i]];
            } else { fprintf(stderr, "usage: TouchReceiver [--self-test] [--output PATH]\n"); return 64; }
        }
        EventLogger *logger = [[EventLogger alloc] initWithPath:outputPath];
        if (!logger) { perror("TouchReceiver output (path must be new and safe to create)"); return 1; }
        [NSApplication sharedApplication]; [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSRect frame = NSMakeRect(100, 100, 760, 540);
        NSWindow *window = [[NSWindow alloc] initWithContentRect:frame styleMask:(NSWindowStyleMaskTitled|NSWindowStyleMaskClosable|NSWindowStyleMaskMiniaturizable|NSWindowStyleMaskResizable) backing:NSBackingStoreBuffered defer:NO];
        window.title = @"BigSurf AppKit Touch Receiver"; window.acceptsMouseMovedEvents = YES;
        ReceiverScrollView *scrollView = [[ReceiverScrollView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
        scrollView.hasVerticalScroller = YES; scrollView.hasHorizontalScroller = YES;
        TouchReceiverView *view = [[TouchReceiverView alloc] initWithFrame:NSMakeRect(0, 0, 1000, 760)];
        view.logger = logger; view.dragOrigin = NSMakePoint(318, 650); scrollView.documentView = view; window.contentView = scrollView;
        ReceiverAppDelegate *delegate = [ReceiverAppDelegate new]; delegate.logger = logger; window.delegate = delegate; [NSApp setDelegate:delegate];
        [window center]; [window makeKeyAndOrderFront:nil]; [NSApp activateIgnoringOtherApps:YES];
        [scrollView.contentView scrollToPoint:NSMakePoint(0, 220)]; [scrollView reflectScrolledClipView:scrollView.contentView];
        [logger record:@"receiver_started" fields:@{ @"window_width": @(frame.size.width), @"window_height": @(frame.size.height), @"touch_types_requested": @[@"direct", @"indirect"] }];
        [NSApp run];
    }
    return 0;
}
