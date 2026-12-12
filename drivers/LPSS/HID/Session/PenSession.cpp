// SPDX-License-Identifier: BSD-3-Clause
// Session-local Quartz tablet adapter; no service installation or permission
// changes occur unless the operator explicitly runs --request-access.
#include "../PenCadence.hpp"
#include "../PenSettings.hpp"
#include "../TouchPlacement.hpp"
#include <ApplicationServices/ApplicationServices.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <IOKit/hidsystem/IOLLEvent.h>
#include <dispatch/dispatch.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <signal.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <time.h>
#include <algorithm>
#include <cassert>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
// OpenTabletDriver MacOSVirtualMouse.ApplyTabletValues uses this 32-bit sentinel
// to have WindowServer attach the current modifier state when it posts the event.
// A per-point CGEventSourceFlagsState query adds a synchronous WindowServer round
// trip to the HID run loop and races a modifier transition between query and post.
static constexpr CGEventFlags automaticEventFlags=CGEventFlags(UINT32_MAX);
struct Session {
    IOHIDDeviceRef device=nullptr;
    CGEventSourceRef source=nullptr;
    uint8_t buffer[BigSurfPen::reportSize]{};
    BigSurfPen::Events events;
    uint32_t sequence=0;
    bool haveSequence=false;
    uint16_t deviceID=0,tabletID=0;
    uint64_t registryID=0;
    CGDirectDisplayID display=0;
    void (*verifyEvent)(CGEventRef,BigSurfPen::Event,const BigSurfTouch::Pen &)=nullptr;
    void (*verifyKey)(CGEventRef)=nullptr;
    bool (*isOneNoteCanvasFrontmost)()=nullptr;
    bool dryRun=false;unsigned testEvents=0;CGPoint lastPoint=CGPointZero;
    // Microsoft OneNote.app (macOS 25G241) workaround: -[ONPageView tabletProximity:]
    // sets ONInkManager selectedTool = 6 (Stroke Eraser) on eraser enter and calls
    // -[ONInkManager resetInkToolsToDefault] (compiled as an empty retq no-op) on
    // eraser leave, while pen enter only restores _lastSelectedDrawingTool when
    // selectedTool == 0. Posting unmodified kVK_Escape (0x35) on eraser leave reaches
    // -[ONPageView handleCanvasHotKey:] -> sendVkey: (MsoCF::CKeyEventArgs) to reset
    // selectedTool to 0 before pen enter arrives. Removable once OneNote resets
    // selectedTool on eraser proximity leave or restores pen from selectedTool == 6.
    // oneNoteEraserLatched caches the eraser-enter frontmost check across moves and
    // strokes; lastOneNoteResetNs (nanoseconds from now()) gates rapid-flip pen
    // re-announcement; oneNoteReannounceToken cancels stale timers on Enter,
    // LeftDown, Leave, or release().
    bool oneNoteEraserLatched=false;
    uint64_t lastOneNoteResetNs=0;
    uint32_t oneNoteEraserResets=0,oneNoteReannounceToken=0;
    // #641 settings from org.bigsurf.pen-session (aced writes the any-user
    // domain) and the readout file that shows what is applied.
    BigSurfPen::Mapper mapper;
    CFStringRef domain=CFSTR("org.bigsurf.pen-session");
    std::string statePath;
    uint32_t loads=0,strokes=0,barrelPresses=0,hoverDropped=0;
    int32_t peak=0,peakMapped=0,lastPeak=0,lastPeakMapped=0;
    // #956 the sample's pressure before the curve, posted in kCGTabletEventVendor1
    // so Ace's Pen pane can show the force next to what apps receive.
    int32_t rawPressure=0;
    // #83 readouts of the events as posted, counted in send().
    int32_t pressurePeakPosted=0;uint32_t proximityEnters=0,proximityLeaves=0,eraserEnters=0,eraserStrokes=0,pressurePoints=0,tiltPoints=0;
    double tiltXPeak=0,tiltYPeak=0;
    // #805 how the pen reached Quartz, read back from each event before it is
    // posted: tablet-point mouse events, proximity events, and pen mouse events
    // without the tablet subtype (plain mouse delivery; stays 0).
    uint32_t tabletPoints=0,proximityEvents=0,plainMouse=0;
    double lastContactPressure=0,lastTiltX=0,lastTiltY=0;
    int64_t lastPointerType=0,lastVendorPointerType=0,postedDeviceID=0;
    // #688 the touch pointer the kernel hands over (bridge report 2) and its readouts.
    BigSurfTouchPlacement::PointerPoster touch;
    uint32_t touchSequence=0;bool haveTouchSequence=false,touchRoute=false;
    uint32_t touchPosts=0,touchPresses=0,touchDropped=0,touchLastClicks=0,displaysOnline=0;
    CGPoint touchLast=CGPointZero;CGRect touchBounds=CGRectZero,penBounds=CGRectZero;CGDirectDisplayID touchDisplay=0;bool touchBuiltin=false;
    // #814 second pointer channel for BigSurfVirtualTouch (BigSurfVirtualTouchBridge):
    // report 2 carries the bound CGDirectDisplayID in bytes 12..15, mapped strictly inside
    // that display's CGDisplayBounds and dropped when that display is not online.
    IOHIDDeviceRef virtualDevice=nullptr;
    uint8_t virtualBuffer[BigSurfPen::reportSize]{};
    uint64_t virtualRegistryID=0;
    BigSurfTouchPlacement::PointerPoster virtualTouch;
    uint32_t virtualTouchSequence=0;bool haveVirtualTouchSequence=false,virtualTouchRoute=false;
    uint32_t virtualTouchPosts=0,virtualTouchPresses=0,virtualTouchDropped=0,virtualTouchLastClicks=0;
    uint32_t virtualTouchAcks=0,virtualTouchAckFailures=0,virtualLastAck=0;
    CGPoint virtualTouchLast=CGPointZero;CGRect virtualTouchBounds=CGRectZero;
    CGDirectDisplayID virtualTouchDisplay=0;bool virtualTouchBuiltin=false;
    void (*verifyVirtualTouch)(CGEventRef,BigSurfTouchPlacement::Step,CGPoint)=nullptr;
    uint64_t doubleClickNs=500000000;
    std::vector<BigSurfTouchPlacement::Display> testDisplays; // dry run only
    std::vector<BigSurfTouchPlacement::Display> activeDisplays;
    mach_timebase_info_data_t timebase{1,1};
    BigSurfPen::Cadence reportGaps,callbackGaps,reportAges,dragPosts;
    uint64_t previousContactReport=0,previousContactCallback=0;
    uint64_t contactReports=0,sequenceGaps=0,invalidTimestamps=0;
    uint64_t nanos(uint64_t ticks) const {return uint64_t((__uint128_t(ticks)*timebase.numer)/timebase.denom);}
    uint64_t now() const {return nanos(mach_absolute_time());}
    void (*verifyTouch)(CGEventRef,BigSurfTouchPlacement::Step,CGPoint)=nullptr;
    // Active displays, main first (CGGetActiveDisplayList's order), in global coordinates.
    void refreshDisplays() {
        std::vector<BigSurfTouchPlacement::Display> list;
        CGDirectDisplayID ids[16];uint32_t count=0;
        if(CGGetActiveDisplayList(16,ids,&count)!=kCGErrorSuccess)return;
        for(uint32_t i=0;i<count;i++) {
            const CGRect b=CGDisplayBounds(ids[i]);BigSurfTouchPlacement::Display d;
            d.id=ids[i];d.builtin=CGDisplayIsBuiltin(ids[i]);d.bounds={b.origin.x,b.origin.y,b.size.width,b.size.height};
            list.push_back(d);
        }
        activeDisplays=std::move(list);
    }
    // The panel: --display when given, else the built-in display, else the main display.
    bool panel(BigSurfTouchPlacement::Display &out) {
        if(dryRun&&testDisplays.empty()){out=BigSurfTouchPlacement::Display{};out.bounds={0,0,1920,1080};return true;}
        const auto &list=dryRun?testDisplays:activeDisplays;
        const int i=BigSurfTouchPlacement::panelIndex(list.data(),list.size(),display);
        if(i<0)return false;out=list[size_t(i)];return true;
    }
    // Exact bound display for BigSurfVirtualTouch (#814); refreshes activeDisplays once on
    // a cache miss so a newly attached virtual display is found without waiting for a
    // reconfiguration callback, and never falls back to the built-in or main display.
    bool boundDisplay(uint32_t id,BigSurfTouchPlacement::Display &out) {
        const auto &list=dryRun?testDisplays:activeDisplays;
        int i=BigSurfTouchPlacement::boundDisplayIndex(list.data(),list.size(),id);
        if(i<0&&!dryRun&&id) {
            refreshDisplays();
            i=BigSurfTouchPlacement::boundDisplayIndex(activeDisplays.data(),activeDisplays.size(),id);
        }
        if(i<0)return false;
        out=list[size_t(i)];
        return true;
    }
    void send(BigSurfPen::Event kind,const BigSurfTouch::Pen &p,CGEventTimestamp timestamp=0) {
        using BigSurfPen::Event;
        BigSurfTouchPlacement::Display d;const bool have=panel(d);
        if(have)penBounds=CGRectMake(d.bounds.x,d.bounds.y,d.bounds.width,d.bounds.height);
        const auto mapped=BigSurfTouchPlacement::toGlobal(d.bounds,p.x,p.y,65535);
        CGPoint point=have?CGPointMake(mapped.x,mapped.y):lastPoint;
        CGPoint delta=CGPointMake(point.x-lastPoint.x,point.y-lastPoint.y);lastPoint=point;
        CGEventType type=kCGEventMouseMoved;CGMouseButton button=kCGMouseButtonLeft;
        // pen.barrel-button "middle-click": the barrel is the centre button.
        const bool middle=mapper.settings.barrel==BigSurfPen::Barrel::MiddleClick;
        const CGMouseButton barrel=middle?kCGMouseButtonCenter:kCGMouseButtonRight;
        switch(kind) {
            case Event::LeftDown:type=kCGEventLeftMouseDown;break;case Event::LeftUp:type=kCGEventLeftMouseUp;break;
            case Event::RightDown:type=middle?kCGEventOtherMouseDown:kCGEventRightMouseDown;button=barrel;break;
            case Event::RightUp:type=middle?kCGEventOtherMouseUp:kCGEventRightMouseUp;button=barrel;break;
            case Event::Move:if(BigSurfPen::Events::left(p))type=kCGEventLeftMouseDragged;
                else if(BigSurfPen::Events::right(p)){type=middle?kCGEventOtherMouseDragged:kCGEventRightMouseDragged;button=barrel;}break;
            default:break;
        }
        const bool proximity=kind==Event::Enter||kind==Event::Leave;
        const uint16_t tabletDevice=BigSurfPen::quartzDeviceID(deviceID);
        // #805 a proximity event starts from an empty event, as OpenTabletDriver
        // posts it: CGEvent fields live in a union chosen by the type, so a mouse
        // event retyped to proximity keeps stale mouse data in the proximity slots.
        CGEventRef event=proximity?CGEventCreate(source):CGEventCreateMouseEvent(source,type,point,button);if(!event)return;
        const bool measure=timestamp&&!dryRun&&type==kCGEventLeftMouseDragged;
        // The sentinel includes kCGEventFlagMaskNonCoalesced, so drag samples stay
        // distinct while WindowServer supplies the modifier bits at post time.
        CGEventSetFlags(event,automaticEventFlags);
        if(timestamp)CGEventSetTimestamp(event,timestamp);
        if(proximity) {
            CGEventSetType(event,kCGEventTabletProximity);
            CGEventSetLocation(event,point);
            CGEventSetIntegerValueField(event,kCGTabletProximityEventVendorID,0x04f3);
            CGEventSetIntegerValueField(event,kCGTabletProximityEventTabletID,0x4374);
            CGEventSetIntegerValueField(event,kCGTabletProximityEventPointerID,p.id);
            CGEventSetIntegerValueField(event,kCGTabletProximityEventDeviceID,tabletDevice);
            CGEventSetIntegerValueField(event,kCGTabletProximityEventSystemTabletID,tabletID);
            CGEventSetIntegerValueField(event,kCGTabletProximityEventVendorUniqueID,int64_t(registryID));
            CGEventSetIntegerValueField(event,kCGTabletProximityEventPointerType,BigSurfPen::Events::eraser(p)?NX_TABLET_POINTER_ERASER:NX_TABLET_POINTER_PEN);
            CGEventSetIntegerValueField(event,kCGTabletProximityEventVendorPointerType,BigSurfPen::Events::eraser(p)?BigSurfPen::vendorEraser:BigSurfPen::vendorPen);
            CGEventSetIntegerValueField(event,kCGTabletProximityEventEnterProximity,kind==Event::Enter);
            uint32_t capabilities=NX_TABLET_CAPABILITY_DEVICEIDMASK|NX_TABLET_CAPABILITY_ABSXMASK|NX_TABLET_CAPABILITY_ABSYMASK|NX_TABLET_CAPABILITY_BUTTONSMASK;
            if(p.hasPressure)capabilities|=NX_TABLET_CAPABILITY_PRESSUREMASK;
            if(p.hasTiltX)capabilities|=NX_TABLET_CAPABILITY_TILTXMASK;
            if(p.hasTiltY)capabilities|=NX_TABLET_CAPABILITY_TILTYMASK;
            CGEventSetIntegerValueField(event,kCGTabletProximityEventCapabilityMask,capabilities);
            if(kind==Event::Enter){++proximityEnters;if(BigSurfPen::Events::eraser(p))++eraserEnters;}else ++proximityLeaves;
            if(CGEventGetType(event)==kCGEventTabletProximity) {
                ++proximityEvents;postedDeviceID=CGEventGetIntegerValueField(event,kCGTabletProximityEventDeviceID);
                lastPointerType=CGEventGetIntegerValueField(event,kCGTabletProximityEventPointerType);
                lastVendorPointerType=CGEventGetIntegerValueField(event,kCGTabletProximityEventVendorPointerType);
            }
        } else {
            CGEventSetIntegerValueField(event,kCGMouseEventSubtype,kCGEventMouseSubtypeTabletPoint);
            CGEventSetDoubleValueField(event,kCGMouseEventDeltaX,delta.x);
            CGEventSetDoubleValueField(event,kCGMouseEventDeltaY,delta.y);
            CGEventSetIntegerValueField(event,kCGTabletEventPointX,p.x);
            CGEventSetIntegerValueField(event,kCGTabletEventPointY,p.y);
            CGEventSetIntegerValueField(event,kCGTabletEventDeviceID,tabletDevice);
            CGEventSetIntegerValueField(event,kCGTabletEventPointButtons,BigSurfPen::Events::left(p)|(BigSurfPen::Events::right(p)<<(middle?2:1)));
            CGEventSetDoubleValueField(event,kCGTabletEventPointPressure,double(p.pressure)/65535);
            CGEventSetDoubleValueField(event,kCGMouseEventPressure,double(p.pressure)/65535);
            CGEventSetIntegerValueField(event,kCGTabletEventVendor1,p.pressure?rawPressure:0);
            const double tiltX=BigSurfPen::quartzTiltX(p.tiltX),tiltY=BigSurfPen::quartzTiltY(p.tiltY);
            CGEventSetDoubleValueField(event,kCGTabletEventTiltX,tiltX);
            CGEventSetDoubleValueField(event,kCGTabletEventTiltY,tiltY);
            if(p.pressure)++pressurePoints;
            pressurePeakPosted=std::max(pressurePeakPosted,p.pressure);
            if(tiltX!=0||tiltY!=0)++tiltPoints;
            tiltXPeak=std::max(tiltXPeak,__builtin_fabs(tiltX));tiltYPeak=std::max(tiltYPeak,__builtin_fabs(tiltY));
            if(kind==Event::LeftDown&&BigSurfPen::Events::eraser(p))++eraserStrokes;
            if(CGEventGetIntegerValueField(event,kCGMouseEventSubtype)==kCGEventMouseSubtypeTabletPoint) {
                ++tabletPoints;lastTiltX=CGEventGetDoubleValueField(event,kCGTabletEventTiltX);
                lastTiltY=CGEventGetDoubleValueField(event,kCGTabletEventTiltY);
                const double posted=CGEventGetDoubleValueField(event,kCGMouseEventPressure);
                if(posted>0)lastContactPressure=posted;
            } else ++plainMouse;
        }
        if(dryRun) {
            auto data=CGEventCreateData(kCFAllocatorDefault,event);assert(data);
            auto copy=CGEventCreateFromData(kCFAllocatorDefault,data);assert(copy);
            if(kind==Event::Enter||kind==Event::Leave) {
                assert(CGEventGetType(copy)==kCGEventTabletProximity);
                assert(CGEventGetIntegerValueField(copy,kCGTabletProximityEventDeviceID)==tabletDevice&&tabletDevice);
                assert(CGEventGetIntegerValueField(copy,kCGTabletProximityEventPointerType)==(BigSurfPen::Events::eraser(p)?3:1));
            } else {
                assert(CGEventGetIntegerValueField(copy,kCGTabletEventDeviceID)==tabletDevice);
                assert(__builtin_fabs(CGEventGetDoubleValueField(copy,kCGTabletEventPointPressure)-double(p.pressure)/65535)<0.0001);
                assert(__builtin_fabs(CGEventGetDoubleValueField(copy,kCGTabletEventTiltX)-BigSurfPen::quartzTiltX(p.tiltX))<0.0001);
                assert(__builtin_fabs(CGEventGetDoubleValueField(copy,kCGTabletEventTiltY)-BigSurfPen::quartzTiltY(p.tiltY))<0.0001);
            }
            if(verifyEvent)verifyEvent(copy,kind,p);
            CFRelease(copy);CFRelease(data);++testEvents;
        } else if(measure) {
            const uint64_t postStart=now();
            CGEventPost(kCGHIDEventTap,event);
            dragPosts.add(now()-postStart);
        } else CGEventPost(kCGHIDEventTap,event);
        CFRelease(event);
    }
    void release() {
        ++oneNoteReannounceToken;
        oneNoteEraserLatched=false;
        const uint32_t leaves=proximityLeaves;
        events.release([this](auto k,const auto &p){send(k,p);});haveSequence=false;
        previousContactReport=previousContactCallback=0;
        if(proximityLeaves!=leaves)writeState();
    }
    void postTouch(const BigSurfTouchPlacement::Step &step,CGPoint point) {
        using BigSurfTouchPlacement::Mouse;
        CGEventType type=kCGEventMouseMoved;CGMouseButton button=kCGMouseButtonLeft;
        switch(step.kind) {
            case Mouse::Moved:break;
            case Mouse::LeftDown:type=kCGEventLeftMouseDown;break;case Mouse::LeftUp:type=kCGEventLeftMouseUp;break;
            case Mouse::LeftDragged:type=kCGEventLeftMouseDragged;break;
            case Mouse::RightDown:type=kCGEventRightMouseDown;button=kCGMouseButtonRight;break;
            case Mouse::RightUp:type=kCGEventRightMouseUp;button=kCGMouseButtonRight;break;
            case Mouse::RightDragged:type=kCGEventRightMouseDragged;button=kCGMouseButtonRight;break;
        }
        auto event=CGEventCreateMouseEvent(source,type,point,button);if(!event){++touchDropped;return;}
        CGEventSetFlags(event,automaticEventFlags);
        if(step.clicks)CGEventSetIntegerValueField(event,kCGMouseEventClickState,step.clicks);
        if(dryRun) {
            auto data=CGEventCreateData(kCFAllocatorDefault,event);assert(data);
            auto copy=CGEventCreateFromData(kCFAllocatorDefault,data);assert(copy);
            const CGPoint at=CGEventGetLocation(copy);
            assert(__builtin_fabs(at.x-point.x)<0.001&&__builtin_fabs(at.y-point.y)<0.001&&CGEventGetType(copy)==type);
            if(verifyTouch)verifyTouch(copy,step,point);
            CFRelease(copy);CFRelease(data);++testEvents;
        } else CGEventPost(kCGHIDEventTap,event);
        CFRelease(event);++touchPosts;touchLast=point;
        if(step.kind==Mouse::LeftDown||step.kind==Mouse::RightDown){++touchPresses;touchLastClicks=step.clicks;}
    }
    // Buttons the helper pressed and the kernel can no longer release (stream break, bridge gone).
    void touchRelease() {
        BigSurfTouchPlacement::Step steps[2];const unsigned n=touch.release(steps);
        for(unsigned i=0;i<n;i++)postTouch(steps[i],touchLast);
        haveTouchSequence=false;if(n)writeState();
    }
    void touchInput(const uint8_t *bytes,size_t length) {
        BigSurfPen::TouchPointer t;uint32_t seq;
        if(!BigSurfPen::decodePointer(bytes,length,t,seq)||t.displayID){++touchDropped;touchRelease();return;}
        const bool first=!haveTouchSequence;
        if(!first&&seq!=touchSequence+1)touchRelease();
        touchSequence=seq;haveTouchSequence=true;
        if(!dryRun&&(first||(t.buttons&&!touch.buttons)))refreshDisplays();
        BigSurfTouchPlacement::Display d;
        if(!panel(d)){++touchDropped;touchRelease();ackTouch(seq);return;}
        const auto g=BigSurfTouchPlacement::toGlobal(d.bounds,t.x,t.y,32767);const CGPoint point=CGPointMake(g.x,g.y);
        touchDisplay=d.id;touchBuiltin=d.builtin;touchBounds=CGRectMake(d.bounds.x,d.bounds.y,d.bounds.width,d.bounds.height);
        BigSurfTouchPlacement::Step steps[5];
        const unsigned n=touch.accept(t.buttons,g,clock_gettime_nsec_np(CLOCK_UPTIME_RAW),doubleClickNs,steps);
        bool lifted=false;
        for(unsigned i=0;i<n;i++){postTouch(steps[i],point);
            lifted=lifted||steps[i].kind==BigSurfTouchPlacement::Mouse::LeftUp||steps[i].kind==BigSurfTouchPlacement::Mouse::RightUp;}
        ackTouch(seq);
        if(lifted)writeState();
    }
    void postVirtualTouch(const BigSurfTouchPlacement::Step &step,CGPoint point) {
        using BigSurfTouchPlacement::Mouse;
        CGEventType type=kCGEventMouseMoved;CGMouseButton button=kCGMouseButtonLeft;
        switch(step.kind) {
            case Mouse::Moved:break;
            case Mouse::LeftDown:type=kCGEventLeftMouseDown;break;case Mouse::LeftUp:type=kCGEventLeftMouseUp;break;
            case Mouse::LeftDragged:type=kCGEventLeftMouseDragged;break;
            case Mouse::RightDown:type=kCGEventRightMouseDown;button=kCGMouseButtonRight;break;
            case Mouse::RightUp:type=kCGEventRightMouseUp;button=kCGMouseButtonRight;break;
            case Mouse::RightDragged:type=kCGEventRightMouseDragged;button=kCGMouseButtonRight;break;
        }
        auto event=CGEventCreateMouseEvent(source,type,point,button);if(!event){++virtualTouchDropped;return;}
        CGEventSetFlags(event,automaticEventFlags);
        if(step.clicks)CGEventSetIntegerValueField(event,kCGMouseEventClickState,step.clicks);
        if(dryRun) {
            auto data=CGEventCreateData(kCFAllocatorDefault,event);assert(data);
            auto copy=CGEventCreateFromData(kCFAllocatorDefault,data);assert(copy);
            const CGPoint at=CGEventGetLocation(copy);
            assert(__builtin_fabs(at.x-point.x)<0.001&&__builtin_fabs(at.y-point.y)<0.001&&CGEventGetType(copy)==type);
            if(verifyVirtualTouch)verifyVirtualTouch(copy,step,point);
            CFRelease(copy);CFRelease(data);++testEvents;
        } else CGEventPost(kCGHIDEventTap,event);
        CFRelease(event);++virtualTouchPosts;virtualTouchLast=point;
        if(step.kind==Mouse::LeftDown||step.kind==Mouse::RightDown){++virtualTouchPresses;virtualTouchLastClicks=step.clicks;}
    }
    void virtualTouchRelease() {
        BigSurfTouchPlacement::Step steps[2];const unsigned n=virtualTouch.release(steps);
        for(unsigned i=0;i<n;i++)postVirtualTouch(steps[i],virtualTouchLast);
        haveVirtualTouchSequence=false;if(n)writeState();
    }
    void ackVirtualTouch(uint32_t seq) {
        virtualLastAck=seq;++virtualTouchAcks;
        if(dryRun||!virtualDevice)return;
        uint8_t bytes[BigSurfPen::reportSize];BigSurfPen::encodeRoute(bytes,true,seq);
        if(IOHIDDeviceSetReport(virtualDevice,kIOHIDReportTypeOutput,BigSurfPen::routeReport,bytes,sizeof(bytes))!=kIOReturnSuccess)
            ++virtualTouchAckFailures;
    }
    // Unlike the built-in panel (which only needs helper routing when >1 display is online),
    // BigSurfVirtualTouch never dispatches pointer events through the kernel, so the helper
    // keeps the virtual pointer route enabled whenever the virtual bridge is open (#814).
    void updateVirtualRoute() {
        if(!dryRun&&virtualDevice) {
            uint8_t bytes[BigSurfPen::reportSize];BigSurfPen::encodeRoute(bytes,true);
            const IOReturn r=IOHIDDeviceSetReport(virtualDevice,kIOHIDReportTypeOutput,BigSurfPen::routeReport,bytes,sizeof(bytes));
            std::fprintf(stderr,"Virtual touch pointer route helper: 0x%x\n",r);
            virtualTouchRoute=(r==kIOReturnSuccess);
        } else virtualTouchRoute=dryRun;
        writeState();
    }
    void virtualTouchInput(const uint8_t *bytes,size_t length) {
        BigSurfPen::TouchPointer t;uint32_t seq;
        if(!BigSurfPen::decodePointer(bytes,length,t,seq)||!t.displayID){
            ++virtualTouchDropped;virtualTouchRelease();writeState();return;
        }
        const bool first=!haveVirtualTouchSequence;
        if(!first&&seq!=virtualTouchSequence+1)virtualTouchRelease();
        virtualTouchSequence=seq;haveVirtualTouchSequence=true;
        if(!dryRun&&(first||(t.buttons&&!virtualTouch.buttons)))refreshDisplays();
        BigSurfTouchPlacement::Display d;
        if(!boundDisplay(t.displayID,d)){
            ++virtualTouchDropped;virtualTouchRelease();ackVirtualTouch(seq);writeState();return;
        }
        const auto g=BigSurfTouchPlacement::toGlobal(d.bounds,t.x,t.y,32767);const CGPoint point=CGPointMake(g.x,g.y);
        virtualTouchDisplay=d.id;virtualTouchBuiltin=d.builtin;
        virtualTouchBounds=CGRectMake(d.bounds.x,d.bounds.y,d.bounds.width,d.bounds.height);
        BigSurfTouchPlacement::Step steps[5];
        const unsigned n=virtualTouch.accept(t.buttons,g,clock_gettime_nsec_np(CLOCK_UPTIME_RAW),doubleClickNs,steps);
        bool edge=false;
        for(unsigned i=0;i<n;i++){
            postVirtualTouch(steps[i],point);
            edge=edge||steps[i].kind==BigSurfTouchPlacement::Mouse::LeftDown||steps[i].kind==BigSurfTouchPlacement::Mouse::LeftUp||
                steps[i].kind==BigSurfTouchPlacement::Mouse::RightDown||steps[i].kind==BigSurfTouchPlacement::Mouse::RightUp;
        }
        ackVirtualTouch(seq);
        if(edge)writeState();
    }
    // Report 3 with the sequence just posted: the kernel holds a gesture's scroll until then,
    // and takes the route back after 100 ms without one.
    uint32_t touchAcks=0,touchAckFailures=0,lastAck=0;
    void ackTouch(uint32_t seq) {
        lastAck=seq;++touchAcks;
        if(dryRun||!device)return;
        uint8_t bytes[BigSurfPen::reportSize];BigSurfPen::encodeRoute(bytes,touchRoute,seq);
        if(IOHIDDeviceSetReport(device,kIOHIDReportTypeOutput,BigSurfPen::routeReport,bytes,sizeof(bytes))!=kIOReturnSuccess)++touchAckFailures;
    }
    // Report 3: the kernel hands the touch pointer to this helper while another display is online.
    void updateRoute() {
        if(!dryRun)refreshDisplays();
        const auto &list=dryRun?testDisplays:activeDisplays;
        displaysOnline=uint32_t(list.size());
        const bool want=BigSurfTouchPlacement::helperRoute(list.data(),list.size());
        if(!dryRun&&device) {
            uint8_t bytes[BigSurfPen::reportSize];BigSurfPen::encodeRoute(bytes,want);
            const IOReturn r=IOHIDDeviceSetReport(device,kIOHIDReportTypeOutput,BigSurfPen::routeReport,bytes,sizeof(bytes));
            std::fprintf(stderr,"Touch pointer route %s for %u displays: 0x%x\n",want?"helper":"kernel",displaysOnline,r);
            touchRoute=want&&r==kIOReturnSuccess;
        } else touchRoute=dryRun&&want;
        writeState();
    }
    static void displayChanged(CGDirectDisplayID,CGDisplayChangeSummaryFlags flags,void *context) {
        if(flags&kCGDisplayBeginConfigurationFlag)return;
        auto self=static_cast<Session *>(context);
        dispatch_async(dispatch_get_main_queue(),^{self->updateRoute();});
    }
    static bool pidIsMicrosoftOneNote(int32_t pid) {
        if(pid<=0)return false;
        char path[PROC_PIDPATHINFO_MAXSIZE]{};
        if(proc_pidpath(pid,path,uint32_t(sizeof(path)))<=0)return false;
        path[sizeof(path)-1]='\0';
        static constexpr char suffix[]="/Microsoft OneNote.app/Contents/MacOS/Microsoft OneNote";
        const size_t suffixLen=sizeof(suffix)-1,len=std::strlen(path);
        return len>=suffixLen&&std::strcmp(path+(len-suffixLen),suffix)==0;
    }
    // Check an on-screen front-to-back CGWindowList array: the frontmost visible
    // layer-0 window must belong to OneNote, and OneNote must own no on-screen
    // window at layer > 0 (menu, popup, sheet, or alert) that Escape would dismiss.
    static bool oneNoteCanvasFrontmostInWindowList(CFArrayRef list,bool (*pidMatches)(int32_t)) {
        if(!list||!pidMatches)return false;
        auto readInt32=[](CFDictionaryRef w,CFStringRef key,int32_t &out)->bool{
            auto n=static_cast<CFNumberRef>(CFDictionaryGetValue(w,key));
            return n&&CFGetTypeID(n)==CFNumberGetTypeID()&&CFNumberGetValue(n,kCFNumberSInt32Type,&out);
        };
        int32_t frontPid=0;
        bool foundFront=false;
        const CFIndex count=CFArrayGetCount(list);
        for(CFIndex i=0;i<count;i++) {
            auto w=static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list,i));
            if(!w||CFGetTypeID(w)!=CFDictionaryGetTypeID())continue;
            int32_t layer=0,pid=0;
            if(!readInt32(w,kCGWindowLayer,layer)||!readInt32(w,kCGWindowOwnerPID,pid)||pid<=0)continue;
            if(layer!=0)continue;
            double alpha=1.0;
            if(auto a=static_cast<CFNumberRef>(CFDictionaryGetValue(w,kCGWindowAlpha))) {
                if(CFGetTypeID(a)!=CFNumberGetTypeID()||!CFNumberGetValue(a,kCFNumberDoubleType,&alpha))continue;
            }
            if(!std::isfinite(alpha)||alpha<=0.0)continue;
            auto boundsDict=static_cast<CFDictionaryRef>(CFDictionaryGetValue(w,kCGWindowBounds));
            CGRect bounds=CGRectZero;
            if(!boundsDict||CFGetTypeID(boundsDict)!=CFDictionaryGetTypeID()||
               !CGRectMakeWithDictionaryRepresentation(boundsDict,&bounds))continue;
            if(!std::isfinite(bounds.size.width)||!std::isfinite(bounds.size.height)||
               bounds.size.width<=0.0||bounds.size.height<=0.0)continue;
            frontPid=pid;
            foundFront=true;
            break;
        }
        if(!foundFront||!pidMatches(frontPid))return false;
        for(CFIndex i=0;i<count;i++) {
            auto w=static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list,i));
            if(!w||CFGetTypeID(w)!=CFDictionaryGetTypeID())continue;
            int32_t layer=0,pid=0;
            if(readInt32(w,kCGWindowOwnerPID,pid)&&pid==frontPid&&
               readInt32(w,kCGWindowLayer,layer)&&layer>0)return false;
        }
        return true;
    }
    static bool liveOneNoteCanvasFrontmost() {
        CFArrayRef list=CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly|kCGWindowListExcludeDesktopElements,kCGNullWindowID);
        if(!list)return false;
        const bool ok=oneNoteCanvasFrontmostInWindowList(list,pidIsMicrosoftOneNote);
        CFRelease(list);
        return ok;
    }
    bool oneNoteFrontmost() const {
        if(isOneNoteCanvasFrontmost)return isOneNoteCanvasFrontmost();
        return dryRun?false:liveOneNoteCanvasFrontmost();
    }
    bool shouldScheduleOneNoteReannounce(uint64_t nowNs) const {
        return mapper.settings.eraser==BigSurfPen::EraserEnd::Erase&&lastOneNoteResetNs!=0&&
               nowNs>=lastOneNoteResetNs&&(nowNs-lastOneNoteResetNs)<80000000ull;
    }
    bool shouldPostOneNoteReannounce(uint32_t token) const {
        return token==oneNoteReannounceToken&&mapper.settings.eraser==BigSurfPen::EraserEnd::Erase&&
               events.previous.range&&!BigSurfPen::Events::eraser(events.previous)&&
               !BigSurfPen::Events::left(events.previous);
    }
    void sendKey(CGKeyCode code,CGEventFlags flags) {
        for(bool down:{true,false}) {
            auto key=CGEventCreateKeyboardEvent(source,code,down);if(!key)return;
            CGEventSetFlags(key,flags);
            if(dryRun){if(verifyKey)verifyKey(key);++testEvents;}else CGEventPost(kCGHIDEventTap,key);
            CFRelease(key);
        }
    }
    // pen.eraser "undo": one Command-Z (kVK_ANSI_Z) per eraser-end contact.
    void sendUndo() {sendKey(CGKeyCode(0x06),kCGEventFlagMaskCommand);}
    // Exit OneNote Stroke Eraser (selectedTool = 6) back to Text mode (0).
    void sendEscape() {sendKey(CGKeyCode(0x35),0);}
    static std::string preference(CFStringRef domain,const char *key) {
        auto name=CFStringCreateWithCString(kCFAllocatorDefault,key,kCFStringEncodingUTF8);
        auto value=CFPreferencesCopyAppValue(name,domain);CFRelease(name);char text[64]{};
        if(value&&CFGetTypeID(value)==CFStringGetTypeID())CFStringGetCString(CFStringRef(value),text,sizeof(text),kCFStringEncodingUTF8);
        else if(value&&CFGetTypeID(value)==CFBooleanGetTypeID())std::strcpy(text,CFBooleanGetValue(CFBooleanRef(value))?"1":"0");
        if(value)CFRelease(value);return text;
    }
    // #957 PenPressureCurvePoints: exactly four numbers; anything else is false.
    static bool preference(CFStringRef domain,const char *key,BigSurfPen::CurvePoints &out) {
        auto name=CFStringCreateWithCString(kCFAllocatorDefault,key,kCFStringEncodingUTF8);
        auto value=CFPreferencesCopyAppValue(name,domain);CFRelease(name);
        double v[4]{};bool ok=value&&CFGetTypeID(value)==CFArrayGetTypeID()&&CFArrayGetCount(CFArrayRef(value))==4;
        for(CFIndex i=0;ok&&i<4;i++) {
            auto n=CFArrayGetValueAtIndex(CFArrayRef(value),i);
            ok=n&&CFGetTypeID(n)==CFNumberGetTypeID()&&CFNumberGetValue(CFNumberRef(n),kCFNumberDoubleType,&v[i]);
        }
        if(value)CFRelease(value);
        if(ok)out={v[0],v[1],v[2],v[3]};
        return ok&&out.valid();
    }
    // At start and on aced's notification. A changed mapping first releases
    // the pen so no button goes down under one mapping and up under another.
    void loadSettings() {
        CFPreferencesAppSynchronize(domain);
        BigSurfPen::Settings s;
        auto curve=preference(domain,BigSurfPen::curveKey),barrel=preference(domain,BigSurfPen::barrelKey);
        auto eraser=preference(domain,BigSurfPen::eraserKey),tilt=preference(domain,BigSurfPen::tiltKey);
        auto hover=preference(domain,BigSurfPen::hoverKey);
        if(!curve.empty()&&!BigSurfPen::parse(curve.c_str(),s.curve))std::fprintf(stderr,"Ignoring %s %s\n",BigSurfPen::curveKey,curve.c_str());
        if(!barrel.empty()&&!BigSurfPen::parse(barrel.c_str(),s.barrel))std::fprintf(stderr,"Ignoring %s %s\n",BigSurfPen::barrelKey,barrel.c_str());
        if(!eraser.empty()&&!BigSurfPen::parse(eraser.c_str(),s.eraser))std::fprintf(stderr,"Ignoring %s %s\n",BigSurfPen::eraserKey,eraser.c_str());
        if(s.curve==BigSurfPen::Curve::Custom&&!preference(domain,BigSurfPen::pointsKey,s.points)) {
            std::fprintf(stderr,"Ignoring %s: not four numbers in 0..1; the custom curve is linear\n",BigSurfPen::pointsKey);
            s.points={};
        }
        s.tilt=tilt!="0";s.hover=hover!="0";   // absent: on
        if(!(s==mapper.settings))release();
        mapper.configure(s);++loads;
        // #688 the system's double-click interval, for the click count of posted touch presses.
        if(auto v=CFPreferencesCopyAppValue(CFSTR("com.apple.mouse.doubleClickThreshold"),kCFPreferencesAnyApplication)) {
            double seconds=0;if(CFGetTypeID(v)==CFNumberGetTypeID()&&CFNumberGetValue(CFNumberRef(v),kCFNumberDoubleType,&seconds)&&seconds>0&&seconds<=5)
                doubleClickNs=uint64_t(seconds*1e9);
            CFRelease(v);
        }
        const auto &k=mapper.points;
        std::fprintf(stderr,"Pen settings: curve %s (%.3f,%.3f %.3f,%.3f), barrel %s, eraser %s, tilt %s, hover %s\n",BigSurfPen::name(s.curve),
                     k.x1,k.y1,k.x2,k.y2,BigSurfPen::name(s.barrel),BigSurfPen::name(s.eraser),s.tilt?"on":"off",s.hover?"on":"off");
        writeState();
    }
    // The readout: <DARWIN_USER_TEMP_DIR>bigsurf-pen-session.state.plist,
    // rewritten on a settings load, a stroke's end, a barrel press, an undo and
    // a proximity enter or leave.
    void writeState() {
        if(statePath.empty())return;
        auto d=CFDictionaryCreateMutable(kCFAllocatorDefault,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
        auto put=[&](const char *key,CFTypeRef value){
            auto name=CFStringCreateWithCString(kCFAllocatorDefault,key,kCFStringEncodingUTF8);
            CFDictionarySetValue(d,name,value);CFRelease(name);CFRelease(value);
        };
        auto text=[&](const char *key,const char *value){put(key,CFStringCreateWithCString(kCFAllocatorDefault,value,kCFStringEncodingUTF8));};
        auto number=[&](const char *key,int64_t value){put(key,CFNumberCreate(kCFAllocatorDefault,kCFNumberSInt64Type,&value));};
        auto real=[&](const char *key,double value){put(key,CFNumberCreate(kCFAllocatorDefault,kCFNumberFloat64Type,&value));};
        auto flag=[&](const char *key,bool value){put(key,CFRetain(value?kCFBooleanTrue:kCFBooleanFalse));};
        const auto &s=mapper.settings;
        text(BigSurfPen::curveKey,BigSurfPen::name(s.curve));text(BigSurfPen::barrelKey,BigSurfPen::name(s.barrel));
        text(BigSurfPen::eraserKey,BigSurfPen::name(s.eraser));flag(BigSurfPen::tiltKey,s.tilt);flag(BigSurfPen::hoverKey,s.hover);
        {   // #957 the curve in effect, as x1, y1, x2, y2.
            const auto &k=mapper.points;const double v[4]={k.x1,k.y1,k.x2,k.y2};CFNumberRef n[4];
            for(int i=0;i<4;i++)n[i]=CFNumberCreate(kCFAllocatorDefault,kCFNumberFloat64Type,&v[i]);
            put(BigSurfPen::pointsKey,CFArrayCreate(kCFAllocatorDefault,(const void **)n,4,&kCFTypeArrayCallBacks));
            for(auto x:n)CFRelease(x);
        }
        number("PenSettingsLoads",loads);number("PenStrokes",strokes);number("PenBarrelPresses",barrelPresses);
        number("PenUndoKeys",mapper.undoKeys);number("PenHoverMovesDropped",hoverDropped);
        number("PenStrokePeakPressure",lastPeak);number("PenStrokePeakPressureMapped",lastPeakMapped);
        number("PenPressurePoints",pressurePoints);number("PenPressurePeakPosted",pressurePeakPosted);number("PenTiltPoints",tiltPoints);
        real("PenTiltXPeak",tiltXPeak);real("PenTiltYPeak",tiltYPeak);
        number("PenProximityEnters",proximityEnters);number("PenProximityLeaves",proximityLeaves);
        number("PenEraserProximityEnters",eraserEnters);number("PenEraserStrokes",eraserStrokes);
        number("PenOneNoteEraserResets",oneNoteEraserResets);
        // #805 tablet delivery against plain mouse delivery.
        number("PenTabletPoints",tabletPoints);number("PenProximityEvents",proximityEvents);number("PenPlainMouseEvents",plainMouse);
        number("PenContactReports",contactReports);number("PenSequenceDiscontinuities",sequenceGaps);
        number("PenInvalidHidTimestamps",invalidTimestamps);
        number("PenHidIntervals",reportGaps.count);number("PenHidIntervalNsTotal",reportGaps.total);
        number("PenHidIntervalNsMax",reportGaps.maximum);number("PenHidIntervalsZero",reportGaps.zeros);
        number("PenCallbackIntervals",callbackGaps.count);number("PenCallbackIntervalNsTotal",callbackGaps.total);
        number("PenCallbackIntervalNsMax",callbackGaps.maximum);
        number("PenHidToCallbackNsMax",reportAges.maximum);
        number("PenDragPosts",dragPosts.count);number("PenDragPostNsMax",dragPosts.maximum);
        real("PenLastContactPressure",lastContactPressure);real("PenLastTiltX",lastTiltX);real("PenLastTiltY",lastTiltY);
        text("PenLastPointerType",lastPointerType==NX_TABLET_POINTER_ERASER?"eraser":lastPointerType==NX_TABLET_POINTER_PEN?"pen":"none");
        number("PenLastVendorPointerType",lastVendorPointerType);number("PenTabletDeviceID",postedDeviceID);
        // #688 where the touch pointer was posted, in global coordinates, and the bounds it was mapped into.
        flag("TouchPointerRouteHelper",touchRoute);number("TouchDisplaysOnline",displaysOnline);
        number("TouchPointerAcks",touchAcks);number("TouchPointerAckFailures",touchAckFailures);
        number("TouchPointerPosts",touchPosts);number("TouchPointerPresses",touchPresses);number("TouchPointerDropped",touchDropped);
        number("TouchLastClickCount",touchLastClicks);real("TouchLastPointX",touchLast.x);real("TouchLastPointY",touchLast.y);
        real("TouchLastBoundsX",touchBounds.origin.x);real("TouchLastBoundsY",touchBounds.origin.y);
        real("TouchLastBoundsWidth",touchBounds.size.width);real("TouchLastBoundsHeight",touchBounds.size.height);
        number("TouchLastDisplay",touchDisplay);flag("TouchLastDisplayBuiltin",touchBuiltin);
        // #814 virtual touch bound-display channel readouts.
        flag("VirtualTouchPointerRouteHelper",virtualTouchRoute);
        number("VirtualTouchPointerAcks",virtualTouchAcks);number("VirtualTouchPointerAckFailures",virtualTouchAckFailures);
        number("VirtualTouchPointerPosts",virtualTouchPosts);number("VirtualTouchPointerPresses",virtualTouchPresses);
        number("VirtualTouchPointerDropped",virtualTouchDropped);number("VirtualTouchLastClickCount",virtualTouchLastClicks);
        real("VirtualTouchLastPointX",virtualTouchLast.x);real("VirtualTouchLastPointY",virtualTouchLast.y);
        real("VirtualTouchLastBoundsX",virtualTouchBounds.origin.x);real("VirtualTouchLastBoundsY",virtualTouchBounds.origin.y);
        real("VirtualTouchLastBoundsWidth",virtualTouchBounds.size.width);real("VirtualTouchLastBoundsHeight",virtualTouchBounds.size.height);
        number("VirtualTouchLastDisplay",virtualTouchDisplay);flag("VirtualTouchLastDisplayBuiltin",virtualTouchBuiltin);
        real("PenLastBoundsX",penBounds.origin.x);real("PenLastBoundsY",penBounds.origin.y);
        real("PenLastBoundsWidth",penBounds.size.width);real("PenLastBoundsHeight",penBounds.size.height);
        auto data=CFPropertyListCreateData(kCFAllocatorDefault,d,kCFPropertyListXMLFormat_v1_0,0,nullptr);CFRelease(d);
        if(!data)return;
        std::string next=statePath+".new";
        int fd=open(next.c_str(),O_CREAT|O_TRUNC|O_WRONLY|O_NOFOLLOW,0600);
        if(fd>=0) {
            bool ok=write(fd,CFDataGetBytePtr(data),size_t(CFDataGetLength(data)))==CFDataGetLength(data);
            close(fd);if(!ok||rename(next.c_str(),statePath.c_str()))unlink(next.c_str());
        }
        CFRelease(data);
    }
    void input(const uint8_t *bytes,size_t length,CGEventTimestamp timestamp=0) {
        if(!dryRun&&activeDisplays.empty())refreshDisplays();
        BigSurfTouchPlacement::Display target;
        if(!panel(target)){release();return;}
        BigSurfTouch::Pen p;uint32_t seq;
        if(!BigSurfPen::decode(bytes,length,p,seq)){release();return;}
        uint16_t did=uint16_t(bytes[26]|bytes[27]<<8),tid=uint16_t(bytes[28]|bytes[29]<<8);
        if(haveSequence&&(did!=deviceID||tid!=tabletID||seq!=sequence+1)){
            ++sequenceGaps;release();
        }
        deviceID=did;tabletID=tid;sequence=seq;haveSequence=true;
        if(p.range&&p.tip&&!dryRun) {
            ++contactReports;
            const uint64_t callbackTime=now();
            if(previousContactCallback)callbackGaps.add(callbackTime-previousContactCallback);
            previousContactCallback=callbackTime;
            if(timestamp&&timestamp<=callbackTime&&timestamp>=previousContactReport) {
                if(previousContactReport)reportGaps.add(timestamp-previousContactReport);
                reportAges.add(callbackTime-timestamp);
                previousContactReport=timestamp;
            } else {
                ++invalidTimestamps;
                previousContactReport=0;
            }
        } else previousContactReport=previousContactCallback=0;
        const int32_t raw=p.pressure;rawPressure=p.hasPressure?raw:0;
        const bool undo=mapper.apply(p);
        if(BigSurfPen::Events::left(p)){if(raw>peak)peak=raw;if(p.pressure>peakMapped)peakMapped=p.pressure;}
        bool changed=undo;
        events.accept(p,[&](auto kind,const auto &pen){
            using BigSurfPen::Event;
            // pen.hover-cursor off: the pointer moves only while a button is down.
            if(kind==Event::Move&&!mapper.settings.hover&&!BigSurfPen::Events::left(pen)&&!BigSurfPen::Events::right(pen)){++hoverDropped;return;}
            if(kind==Event::LeftUp){++strokes;lastPeak=peak;lastPeakMapped=peakMapped;peak=peakMapped=0;changed=true;}
            if(kind==Event::RightDown){++barrelPresses;changed=true;}
            if(kind==Event::LeftDown)++oneNoteReannounceToken;
            if(kind==Event::Enter) {
                if(!dryRun)refreshDisplays();
                changed=true;
                if(mapper.settings.eraser==BigSurfPen::EraserEnd::Erase) {
                    if(BigSurfPen::Events::eraser(pen)) {
                        oneNoteEraserLatched=oneNoteFrontmost();
                        ++oneNoteReannounceToken;
                    } else {
                        oneNoteEraserLatched=false;
                        const uint32_t token=++oneNoteReannounceToken;
                        // Instantaneous (e.g. barrel-button eraser) or <80 ms flips can land
                        // while MsoCF is still draining Escape; re-announce Pen enter at 45 ms
                        // unless a stroke or leave cancels the timer.
                        if(!dryRun&&shouldScheduleOneNoteReannounce(now())) {
                            Session *self=this;
                            dispatch_after(dispatch_time(DISPATCH_TIME_NOW,45*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
                                if(self->shouldPostOneNoteReannounce(token)) {
                                    self->send(BigSurfPen::Event::Enter,self->events.previous);
                                    self->writeState();
                                }
                            });
                        }
                    }
                } else {
                    oneNoteEraserLatched=false;
                    ++oneNoteReannounceToken;
                }
            }
            if(kind==Event::Leave){++oneNoteReannounceToken;changed=true;}
            send(kind,pen,timestamp);
            if(kind==Event::Leave&&oneNoteEraserLatched) {
                oneNoteEraserLatched=false;
                if(mapper.settings.eraser==BigSurfPen::EraserEnd::Erase&&oneNoteFrontmost()) {
                    sendEscape();
                    ++oneNoteEraserResets;
                    lastOneNoteResetNs=now();
                    changed=true;
                }
            }
        });
        if(undo)sendUndo();
        if(changed)writeState();
    }
    static void report(void *context,IOReturn result,void *sender,IOHIDReportType type,uint32_t id,uint8_t *data,
                       CFIndex size,uint64_t ticks) {
        auto self=static_cast<Session *>(context);
        if(sender!=self->device||!self->device)return;
        if(result==kIOReturnSuccess&&type==kIOHIDReportTypeInput&&id==BigSurfPen::pointerReport&&size>=0){self->touchInput(data,size_t(size));return;}
        if(result!=kIOReturnSuccess||type!=kIOHIDReportTypeInput||id!=1||size<0){self->release();return;}
        self->input(data,size_t(size),self->nanos(ticks));
    }
    static void virtualReport(void *context,IOReturn result,void *sender,IOHIDReportType type,uint32_t id,uint8_t *data,
                              CFIndex size,uint64_t) {
        auto self=static_cast<Session *>(context);
        if(sender!=self->virtualDevice||!self->virtualDevice)return;
        if(result==kIOReturnSuccess&&type==kIOHIDReportTypeInput&&id==BigSurfPen::pointerReport&&size>=0){
            self->virtualTouchInput(data,size_t(size));return;
        }
        self->virtualTouchRelease();
    }
    static void matched(void *context,IOReturn result,void *,IOHIDDeviceRef device) {
        auto self=static_cast<Session *>(context);if(result!=kIOReturnSuccess)return;
        if(IOHIDDeviceGetProperty(device,CFSTR("BigSurfVirtualTouchBridge"))==kCFBooleanTrue) {
            if(self->virtualDevice)return;
            if(IOHIDDeviceOpen(device,kIOHIDOptionsTypeNone)!=kIOReturnSuccess)return;
            self->virtualDevice=device;CFRetain(device);
            IORegistryEntryGetRegistryEntryID(IOHIDDeviceGetService(device),&self->virtualRegistryID);
            IOHIDDeviceRegisterInputReportWithTimeStampCallback(device,self->virtualBuffer,sizeof(self->virtualBuffer),virtualReport,self);
            IOHIDDeviceScheduleWithRunLoop(device,CFRunLoopGetMain(),kCFRunLoopDefaultMode);
            std::fprintf(stderr,"BigSurf virtual touch pointer bridge connected (%llu)\n",static_cast<unsigned long long>(self->virtualRegistryID));
            self->haveVirtualTouchSequence=false;self->updateVirtualRoute();
            return;
        }
        if(self->device)return;
        if(IOHIDDeviceGetProperty(device,CFSTR("BigSurfPenBridge"))!=kCFBooleanTrue)return;
        if(IOHIDDeviceOpen(device,kIOHIDOptionsTypeNone)!=kIOReturnSuccess)return;
        self->device=device;CFRetain(device);self->haveSequence=false;
        IORegistryEntryGetRegistryEntryID(IOHIDDeviceGetService(device),&self->registryID);
        IOHIDDeviceRegisterInputReportWithTimeStampCallback(device,self->buffer,sizeof(self->buffer),report,self);
        IOHIDDeviceScheduleWithRunLoop(device,CFRunLoopGetMain(),kCFRunLoopDefaultMode);
        // Initial state is intentionally neutral. A new physical report establishes
        // proximity; never replay a cached tip-down from before helper startup.
        std::fprintf(stderr,"BigSurf pen bridge connected (%llu)\n",static_cast<unsigned long long>(self->registryID));
        self->haveTouchSequence=false;self->updateRoute();
    }
    static void removed(void *context,IOReturn,void *,IOHIDDeviceRef device) {
        auto self=static_cast<Session *>(context);
        if(device&&device==self->virtualDevice) {
            self->virtualTouchRelease();self->virtualTouchRoute=false;
            IOHIDDeviceUnscheduleFromRunLoop(device,CFRunLoopGetMain(),kCFRunLoopDefaultMode);
            IOHIDDeviceClose(device,kIOHIDOptionsTypeNone);CFRelease(device);self->virtualDevice=nullptr;
            self->writeState();return;
        }
        if(device!=self->device||!device)return;
        self->release();self->touchRelease();IOHIDDeviceUnscheduleFromRunLoop(device,CFRunLoopGetMain(),kCFRunLoopDefaultMode);
        IOHIDDeviceClose(device,kIOHIDOptionsTypeNone);CFRelease(device);self->device=nullptr;
    }
};
int main(int argc,char **argv) {
    Session session;
    if(argc==2&&!std::strcmp(argv[1],"--self-test")) {
        session.dryRun=true;session.deviceID=123;session.tabletID=456;session.registryID=789;
        session.source=CGEventSourceCreate(kCGEventSourceStatePrivate);assert(session.source);
        BigSurfTouch::Pen pen{};pen.range=pen.tip=pen.barrel=pen.hasPressure=pen.hasTiltX=pen.hasTiltY=true;
        pen.x=20000;pen.y=30000;pen.pressure=40000;pen.tiltX=-30*65536;pen.tiltY=45*65536;
        auto send=[&](auto e,const auto &p){session.send(e,p);};
        session.events.accept(pen,send);pen.invert=pen.eraser=true;session.events.accept(pen,send);session.release();
        assert(session.testEvents>=9);
        // #805 tablet delivery only, under a non-zero device ID even for the kernel's first pointer (0).
        assert(session.plainMouse==0&&session.tabletPoints==session.testEvents-session.proximityEvents&&session.proximityEvents==4);
        assert(session.postedDeviceID==BigSurfPen::quartzDeviceID(123)&&session.lastVendorPointerType==BigSurfPen::vendorEraser);
        session.deviceID=0;pen.invert=pen.eraser=false;session.events.accept(pen,send);session.release();
        assert(session.postedDeviceID==0x4000&&session.lastVendorPointerType==BigSurfPen::vendorPen&&session.plainMouse==0);
        // Buffered drag samples must preserve hardware time and request no Quartz coalescing.
        session.verifyEvent=[](CGEventRef event,BigSurfPen::Event,const BigSurfTouch::Pen &){
            assert(CGEventGetType(event)==kCGEventLeftMouseDragged);
            assert(CGEventGetFlags(event)&kCGEventFlagMaskNonCoalesced);
            assert(CGEventGetTimestamp(event)==123456789);
        };
        pen.tip=true;pen.barrel=false;
        session.send(BigSurfPen::Event::Move,pen,123456789);
        session.verifyEvent=nullptr;
        // #688 a double tap at the panel's bottom-right corner with the external display to its left and main.
        session.testDisplays={{2,false,{0,0,2560,1440}},{1,true,{2560,300,1440,960}}};session.updateRoute();assert(session.touchRoute);
        session.verifyTouch=[](CGEventRef e,BigSurfTouchPlacement::Step step,CGPoint){
            if(step.clicks)assert(CGEventGetIntegerValueField(e,kCGMouseEventClickState)==step.clicks);};
        uint32_t wireSequence=40;
        for(uint32_t b:{0u,1u,0u,1u,0u}) {
            uint8_t wire[BigSurfPen::reportSize];BigSurfPen::TouchPointer t;t.x=32767;t.y=32767;t.buttons=b;
            BigSurfPen::encodePointer(wire,t,++wireSequence);session.touchInput(wire,sizeof(wire));
        }
        assert(session.touchPosts==5&&session.touchPresses==2&&session.touchLastClicks==2&&session.touchDisplay==1);
        assert(session.touchLast.x==2560+1439&&session.touchLast.y==300+959);
        assert(session.touchAcks==5&&session.lastAck==wireSequence);
        // #814 virtual touch channel: active even with only the built-in display online,
        // posts inside the bound display's bounds, drops offline display IDs without falling
        // back to the panel/main display, and leaves panel touch counters untouched.
        const uint32_t panelPostsBefore=session.touchPosts,panelPressesBefore=session.touchPresses;
        session.testDisplays={{7,true,{0,0,1440,960}}};
        session.updateRoute();session.updateVirtualRoute();
        assert(!session.touchRoute&&session.virtualTouchRoute);
        char stateTemplate[]="/tmp/bigsurf-pen-session-selftest-XXXXXX";
        const int stateFd=mkstemp(stateTemplate);assert(stateFd>=0);close(stateFd);
        session.statePath=stateTemplate;
        uint32_t vtSeq=0;
        for(uint32_t b:{0u,1u,0u}) {
            uint8_t wire[BigSurfPen::reportSize];BigSurfPen::TouchPointer t;
            t.x=16384;t.y=16384;t.buttons=b;t.displayID=7;
            BigSurfPen::encodePointer(wire,t,++vtSeq);
            assert(wire[12]==7&&wire[13]==0&&wire[14]==0&&wire[15]==0);
            session.virtualTouchInput(wire,sizeof(wire));
        }
        assert(session.virtualTouchDisplay==7&&session.virtualTouchBuiltin);
        assert(session.virtualTouchLast.x>=session.virtualTouchBounds.origin.x&&
               session.virtualTouchLast.x<session.virtualTouchBounds.origin.x+session.virtualTouchBounds.size.width&&
               session.virtualTouchLast.y>=session.virtualTouchBounds.origin.y&&
               session.virtualTouchLast.y<session.virtualTouchBounds.origin.y+session.virtualTouchBounds.size.height);
        assert(session.virtualTouchPosts==3&&session.virtualTouchPresses==1&&session.virtualTouchAckFailures==0&&session.virtualTouchDropped==0);
        assert(session.virtualTouchAcks==3&&session.virtualLastAck==vtSeq);
        // Secondary bound display with negative origin, plus an offline display ID that must be dropped.
        session.testDisplays={{7,true,{0,0,1440,960}},{0x12345678u,false,{-2360,180,2360,1640}}};
        for(uint32_t b:{0u,1u,0u}) {
            uint8_t wire[BigSurfPen::reportSize];BigSurfPen::TouchPointer t;
            t.x=32767;t.y=32767;t.buttons=b;t.displayID=0x12345678u;
            BigSurfPen::encodePointer(wire,t,++vtSeq);
            session.virtualTouchInput(wire,sizeof(wire));
        }
        assert(session.virtualTouchDisplay==0x12345678u&&!session.virtualTouchBuiltin);
        assert(session.virtualTouchLast.x==-1&&session.virtualTouchLast.y==180+1639);
        assert(session.virtualTouchPosts==6&&session.virtualTouchPresses==2&&session.virtualTouchDropped==0);
        {
            uint8_t wire[BigSurfPen::reportSize];BigSurfPen::TouchPointer t;
            t.x=1000;t.y=1000;t.buttons=1;t.displayID=999;
            BigSurfPen::encodePointer(wire,t,++vtSeq);
            session.virtualTouchInput(wire,sizeof(wire));
        }
        assert(session.virtualTouchPosts==6&&session.virtualTouchPresses==2&&session.virtualTouchDropped==1);
        assert(session.touchPosts==panelPostsBefore&&session.touchPresses==panelPressesBefore);
        {
            auto url=CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault,reinterpret_cast<const UInt8 *>(stateTemplate),
                                                             CFIndex(std::strlen(stateTemplate)),false);
            assert(url);
            CFReadStreamRef stream=CFReadStreamCreateWithFile(kCFAllocatorDefault,url);assert(stream&&CFReadStreamOpen(stream));
            auto plist=static_cast<CFDictionaryRef>(CFPropertyListCreateWithStream(kCFAllocatorDefault,stream,0,kCFPropertyListImmutable,nullptr,nullptr));
            CFReadStreamClose(stream);CFRelease(stream);CFRelease(url);unlink(stateTemplate);
            assert(plist&&CFGetTypeID(plist)==CFDictionaryGetTypeID());
            auto intVal=[&](CFStringRef k){
                auto n=static_cast<CFNumberRef>(CFDictionaryGetValue(plist,k));assert(n);
                long long v=0;assert(CFNumberGetValue(n,kCFNumberLongLongType,&v));return v;
            };
            assert(intVal(CFSTR("VirtualTouchLastDisplay"))==0x12345678LL);
            assert(intVal(CFSTR("VirtualTouchPointerPresses"))==2);
            assert(intVal(CFSTR("VirtualTouchPointerAckFailures"))==0);
            assert(intVal(CFSTR("VirtualTouchPointerDropped"))==1);
            assert(intVal(CFSTR("PenOneNoteEraserResets"))==0);
            CFRelease(plist);
        }
        // Production Session::oneNoteCanvasFrontmostInWindowList against synthetic
        // window lists (other apps, transparent overlays, and OneNote popups/sheets).
        {
            auto makeWin=[](int32_t pid,int32_t layer,double alpha,CGRect bounds){
                auto d=CFDictionaryCreateMutable(kCFAllocatorDefault,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
                auto addI=[&](CFStringRef k,int32_t v){auto n=CFNumberCreate(kCFAllocatorDefault,kCFNumberSInt32Type,&v);CFDictionarySetValue(d,k,n);CFRelease(n);};
                addI(kCGWindowOwnerPID,pid);addI(kCGWindowLayer,layer);
                auto a=CFNumberCreate(kCFAllocatorDefault,kCFNumberDoubleType,&alpha);CFDictionarySetValue(d,kCGWindowAlpha,a);CFRelease(a);
                auto b=CGRectCreateDictionaryRepresentation(bounds);CFDictionarySetValue(d,kCGWindowBounds,b);CFRelease(b);
                return d;
            };
            auto isOneNotePid=[](int32_t pid){return pid==42;};
            auto checkList=[&](std::initializer_list<CFDictionaryRef> wins){
                std::vector<const void *> ptrs(wins.begin(),wins.end());
                auto arr=CFArrayCreate(kCFAllocatorDefault,ptrs.empty()?nullptr:ptrs.data(),CFIndex(ptrs.size()),&kCFTypeArrayCallBacks);
                const bool r=Session::oneNoteCanvasFrontmostInWindowList(arr,isOneNotePid);
                CFRelease(arr);for(auto w:wins)CFRelease(w);return r;
            };
            assert(!checkList({}));
            assert(checkList({makeWin(99,20,1.0,CGRectMake(0,0,1440,30)),
                              makeWin(77,0,0.0,CGRectMake(0,0,1440,960)),
                              makeWin(78,0,1.0,CGRectMake(0,0,0,100)),
                              makeWin(42,0,1.0,CGRectMake(10,10,800,600))}));
            assert(!checkList({makeWin(77,0,1.0,CGRectMake(0,0,100,100)),
                               makeWin(42,0,1.0,CGRectMake(10,10,800,600))}));
            assert(!checkList({makeWin(42,101,1.0,CGRectMake(20,20,200,300)),
                               makeWin(42,0,1.0,CGRectMake(10,10,800,600))}));
        }
        // Production Session::input and Session::release OneNote state transitions:
        // frontmost checks limited to eraser Enter/Leave, instantaneous flip reset,
        // and rapid-flip re-announce cancellation.
        {
            static int frontmostCalls=0,escKeys=0;
            static bool frontmostResult=true;
            frontmostCalls=0;escKeys=0;frontmostResult=true;
            Session s;s.dryRun=true;s.source=session.source;
            s.isOneNoteCanvasFrontmost=[](){++frontmostCalls;return frontmostResult;};
            s.verifyKey=[](CGEventRef k){
                assert(CGEventGetIntegerValueField(k,kCGKeyboardEventKeycode)==0x35);
                assert(CGEventGetFlags(k)==0);
                ++escKeys;
            };
            uint32_t seq=0;uint8_t wire[BigSurfPen::reportSize];
            BigSurfTouch::Pen p{};p.id=5;p.range=p.hasPressure=true;p.x=10000;p.y=10000;
            auto submit=[&]{BigSurfPen::encode(wire,p,++seq,123,456);s.input(wire,sizeof(wire));};
            submit();p.tip=true;p.pressure=16000;submit();p.x=11000;submit();p.tip=false;p.pressure=0;submit();
            p.range=false;submit();
            assert(frontmostCalls==0&&escKeys==0);
            p.range=p.invert=true;submit();
            assert(frontmostCalls==1&&s.oneNoteEraserLatched);
            p.x=11500;submit();p.eraser=true;p.pressure=24000;submit();p.x=12000;submit();p.eraser=false;p.pressure=0;submit();
            assert(frontmostCalls==1); // never queried on Move, LeftDown, Drag, or LeftUp
            // Instantaneous in-range flip (Eraser -> Pen) emits Escape and arms <80 ms re-announce window.
            p.invert=false;submit();
            assert(frontmostCalls==2&&escKeys==2&&s.oneNoteEraserResets==1&&!s.oneNoteEraserLatched);
            assert(s.lastOneNoteResetNs!=0);
            assert(s.shouldScheduleOneNoteReannounce(s.lastOneNoteResetNs+10000000ull));
            assert(!s.shouldScheduleOneNoteReannounce(s.lastOneNoteResetNs+80000000ull));
            const uint32_t hoverToken=s.oneNoteReannounceToken;
            p.x=12500;submit();
            assert(s.shouldPostOneNoteReannounce(hoverToken));
            p.tip=true;p.pressure=12000;submit();
            assert(!s.shouldPostOneNoteReannounce(hoverToken));
            p.tip=false;p.pressure=0;p.range=false;submit();
            // release() clears a latched eraser and cancels any re-announce token.
            p.range=p.invert=true;submit();assert(s.oneNoteEraserLatched);
            const uint32_t beforeRelease=s.oneNoteReannounceToken;
            s.release();
            assert(!s.oneNoteEraserLatched&&s.oneNoteReannounceToken!=beforeRelease);
            p.range=true;p.invert=false;submit();p.range=false;submit();
            assert(frontmostCalls==3&&escKeys==2);
        }
        CFRelease(session.source);
        std::puts("Quartz tablet serialization passed: pressure, separate X/Y tilt, eraser, proximity and mouse subtypes; panel and bound-display virtual touch pointers with click counts and offline-display drop; no events posted.");return 0;
    }
    if(argc==2&&!std::strcmp(argv[1],"--request-access")) {
        bool input=IOHIDRequestAccess(kIOHIDRequestTypeListenEvent);
        bool post=CGRequestPostEventAccess();return input&&post?0:2;
    }
    bool agent=false;
    if(argc==3&&!std::strcmp(argv[1],"--display")) {
        char *end=nullptr;unsigned long value=std::strtoul(argv[2],&end,10);
        if(!value||value>UINT32_MAX||*end){std::fprintf(stderr,"Invalid display ID\n");return 2;}session.display=CGDirectDisplayID(value);
    } else if(argc==2&&!std::strcmp(argv[1],"--agent"))agent=true;
    else if(argc!=1){std::fprintf(stderr,"Usage: bigsurf-pen-session [--display ID | --request-access | --agent]\n");return 2;}
    // #391 LaunchAgent (org.bigsurf.pen-session): ask once through the system prompts,
    // then wait for the owner's approval instead of exiting into a launchd respawn loop.
    if(agent&&(IOHIDCheckAccess(kIOHIDRequestTypeListenEvent)!=kIOHIDAccessTypeGranted||!CGPreflightPostEventAccess())) {
        std::fprintf(stderr,"Waiting for Input Monitoring and Accessibility approval.\n");
        IOHIDRequestAccess(kIOHIDRequestTypeListenEvent);CGRequestPostEventAccess();
        while(IOHIDCheckAccess(kIOHIDRequestTypeListenEvent)!=kIOHIDAccessTypeGranted||!CGPreflightPostEventAccess())sleep(5);
    }
    if(IOHIDCheckAccess(kIOHIDRequestTypeListenEvent)!=kIOHIDAccessTypeGranted||!CGPreflightPostEventAccess()) {
        std::fprintf(stderr,"Input Monitoring and Accessibility access are required. Run --request-access from this user session, then relaunch.\n");return 2;
    }
    // Lock an owner-only file in the user's Darwin temporary directory. No root
    // daemon, duplicate stream, or system privacy-database modification.
    char temporary[1024];if(!confstr(_CS_DARWIN_USER_TEMP_DIR,temporary,sizeof(temporary)))return 2;
    std::string path=std::string(temporary)+"bigsurf-pen-session.lock";
    int fd=open(path.c_str(),O_CREAT|O_RDWR|O_NOFOLLOW,0600);struct stat st{};
    if(fd<0||fstat(fd,&st)||st.st_uid!=getuid()||(st.st_mode&077)||!S_ISREG(st.st_mode)||flock(fd,LOCK_EX|LOCK_NB)){std::fprintf(stderr,"A pen helper is already running or the session lock is unavailable.\n");return 2;}
    session.source=CGEventSourceCreate(kCGEventSourceStatePrivate);if(!session.source)return 2;
    if(mach_timebase_info(&session.timebase)!=KERN_SUCCESS||!session.timebase.denom)return 2;
    auto manager=IOHIDManagerCreate(kCFAllocatorDefault,kIOHIDOptionsTypeNone);if(!manager)return 2;
    auto makeMatch=[](int vendor,int product){
        auto d=CFDictionaryCreateMutable(kCFAllocatorDefault,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
        const CFStringRef keys[]={CFSTR(kIOHIDVendorIDKey),CFSTR(kIOHIDProductIDKey),CFSTR(kIOHIDDeviceUsagePageKey),CFSTR(kIOHIDDeviceUsageKey)};
        const int values[]={vendor,product,0xff00,0x584};
        for(unsigned i=0;i<4;i++){auto n=CFNumberCreate(kCFAllocatorDefault,kCFNumberIntType,&values[i]);CFDictionarySetValue(d,keys[i],n);CFRelease(n);}
        return d;
    };
    const void *matches[]={makeMatch(0x04f3,0x4374),makeMatch(0xffff,0x0002)};
    auto multiple=CFArrayCreate(kCFAllocatorDefault,matches,2,&kCFTypeArrayCallBacks);
    IOHIDManagerSetDeviceMatchingMultiple(manager,multiple);
    CFRelease(multiple);CFRelease(matches[0]);CFRelease(matches[1]);
    IOHIDManagerRegisterDeviceMatchingCallback(manager,Session::matched,&session);
    IOHIDManagerRegisterDeviceRemovalCallback(manager,Session::removed,&session);
    IOHIDManagerScheduleWithRunLoop(manager,CFRunLoopGetMain(),kCFRunLoopDefaultMode);
    if(IOHIDManagerOpen(manager,0)!=kIOReturnSuccess){std::fprintf(stderr,"Cannot open HID manager\n");return 2;}
    session.statePath=std::string(temporary)+"bigsurf-pen-session.state.plist";
    session.loadSettings();
    // #688 the kernel's touch pointer route follows the display configuration.
    CGDisplayRegisterReconfigurationCallback(Session::displayChanged,&session);
    int notifyToken=0;Session *settingsTarget=&session;
    notify_register_dispatch(BigSurfPen::settingsNotification,&notifyToken,dispatch_get_main_queue(),^(int){settingsTarget->loadSettings();});
    signal(SIGTERM,SIG_IGN);signal(SIGINT,SIG_IGN);
    dispatch_source_t signals[2];int numbers[]={SIGTERM,SIGINT};
    for(unsigned i=0;i<2;i++) {
        signals[i]=dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL,numbers[i],0,dispatch_get_main_queue());
        dispatch_source_set_event_handler(signals[i],^{CFRunLoopStop(CFRunLoopGetMain());});dispatch_resume(signals[i]);
    }
    CFRunLoopRun();
    CGDisplayRemoveReconfigurationCallback(Session::displayChanged,&session);
    if(session.virtualDevice)Session::removed(&session,kIOReturnSuccess,nullptr,session.virtualDevice);
    if(session.device)Session::removed(&session,kIOReturnSuccess,nullptr,session.device);
    for(auto s:signals){dispatch_source_cancel(s);dispatch_release(s);}
    notify_cancel(notifyToken);
    IOHIDManagerUnscheduleFromRunLoop(manager,CFRunLoopGetMain(),kCFRunLoopDefaultMode);IOHIDManagerClose(manager,0);CFRelease(manager);
    CFRelease(session.source);close(fd);return 0;
}
