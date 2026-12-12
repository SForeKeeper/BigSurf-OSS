// SPDX-License-Identifier: BSD-3-Clause
// Owned consumer checks informed by Wacom ScribbleDemo's WTView and
// TabletApplication. Reference code is neither imported nor executed.
#import <AppKit/AppKit.h>
#define main penSessionEntryPoint
#include "PenSession.cpp"
#undef main
#include <vector>
struct Observed {
    NSEventType type;
    NSUInteger mask,device;
    float pressure;double tabletPressure;
    NSPoint tilt;
    bool entering;
    NSPointingDeviceType tool;
    NSUInteger caps;NSInteger button,clicks,eventNumber;
    NSUInteger vendorPointer;
    int64_t raw,absoluteX,absoluteY;
    CGEventFlags flags;
    CGEventTimestamp timestamp;
};
static std::vector<Observed> observed;
static void verify(CGEventRef quartz,BigSurfPen::Event kind,const BigSurfTouch::Pen &pen) {
    @autoreleasepool {
        NSEvent *event=[NSEvent eventWithCGEvent:quartz];assert(event);
        Observed out{};out.type=event.type;out.device=event.deviceID;
        out.flags=CGEventGetFlags(quartz);out.timestamp=CGEventGetTimestamp(quartz);
        if(kind==BigSurfPen::Event::Enter||kind==BigSurfPen::Event::Leave) {
            assert(event.type==NSEventTypeTabletProximity);
            out.entering=event.enteringProximity;out.tool=event.pointingDeviceType;out.vendorPointer=event.vendorPointingDeviceType;
            // #805 Wacom's general pen and its eraser end, as Qt and Adobe classify the tool.
            assert(out.vendorPointer==(out.tool==NSPointingDeviceTypeEraser?0x80a:0x802));
            assert(event.deviceID!=0);
            assert(out.entering==(kind==BigSurfPen::Event::Enter));
            assert(event.vendorID==0x04f3&&event.tabletID==0x4374);
            assert(event.systemTabletID==456&&event.pointingDeviceID==pen.id);
            assert(event.uniqueID==789);
            const auto caps=event.capabilityMask;out.caps=caps;
            assert(bool(caps&NX_TABLET_CAPABILITY_PRESSUREMASK)==pen.hasPressure);
            assert(bool(caps&NX_TABLET_CAPABILITY_TILTXMASK)==pen.hasTiltX);
            assert(bool(caps&NX_TABLET_CAPABILITY_TILTYMASK)==pen.hasTiltY);
        } else {
            assert(event.type!=NSEventTypeTabletPoint); // Default cursor path has no duplicate pure stream.
            assert(event.subtype==NSEventSubtypeTabletPoint);
            assert(event.absoluteX==pen.x&&event.absoluteY==pen.y);
            assert(event.deviceID!=0);
            out.mask=event.buttonMask;out.tilt=event.tilt;out.button=event.buttonNumber;out.clicks=event.clickCount;out.eventNumber=event.eventNumber;
            out.absoluteX=event.absoluteX;out.absoluteY=event.absoluteY;
            out.tabletPressure=CGEventGetDoubleValueField(event.CGEvent,kCGTabletEventPointPressure);
            out.raw=CGEventGetIntegerValueField(event.CGEvent,kCGTabletEventVendor1);
            // Wacom documents pressure as meaningful on down/up/drag, not hover moves.
            if(event.type!=NSEventTypeMouseMoved)out.pressure=event.pressure;
            if(event.type==NSEventTypeLeftMouseDown||event.type==NSEventTypeRightMouseDown)assert(event.clickCount>=1);
        }
        observed.push_back(out);
    }
}
static void expect(std::initializer_list<NSEventType> types) {
    assert(observed.size()==types.size());size_t i=0;
    for(auto type:types){assert(observed[i].type==type);assert(observed[i++].device==BigSurfPen::quartzDeviceID(123));}
}
// #641: preferences in a test domain (an absolute path, so CFPreferences uses
// that file), loaded by the helper's loadSettings, applied on Session::input
// and read back from the state readout the Surface check reads.
struct Keys { NSEventType type;unsigned short code;NSEventModifierFlags flags;size_t observedIndex; };
static std::vector<Keys> keys;
static void verifyKey(CGEventRef quartz) {
    @autoreleasepool {
        NSEvent *event=[NSEvent eventWithCGEvent:quartz];assert(event);
        keys.push_back({event.type,event.keyCode,event.modifierFlags&NSEventModifierFlagDeviceIndependentFlagsMask,observed.size()});
    }
}
static NSDictionary *readout(const std::string &path) {
    NSDictionary *d=[NSDictionary dictionaryWithContentsOfFile:[NSString stringWithUTF8String:path.c_str()]];assert(d);return d;
}
static void settingsChecks() {
    char dir[]="/tmp/bigsurf-pen641-XXXXXX";assert(mkdtemp(dir));
    std::string domainPath=std::string(dir)+"/org.bigsurf.pen-session";
    auto domain=CFStringCreateWithCString(kCFAllocatorDefault,domainPath.c_str(),kCFStringEncodingUTF8);
    auto set=[&](const char *key,CFPropertyListRef value){
        auto name=CFStringCreateWithCString(kCFAllocatorDefault,key,kCFStringEncodingUTF8);
        CFPreferencesSetValue(name,value,domain,kCFPreferencesCurrentUser,kCFPreferencesAnyHost);CFRelease(name);
        assert(CFPreferencesSynchronize(domain,kCFPreferencesCurrentUser,kCFPreferencesAnyHost));
    };
    Session session;session.dryRun=true;session.verifyEvent=verify;session.verifyKey=verifyKey;session.registryID=789;
    session.source=CGEventSourceCreate(kCGEventSourceStatePrivate);assert(session.source);
    session.domain=domain;session.statePath=std::string(dir)+"/bigsurf-pen-session.state.plist";
    session.loadSettings();
    NSDictionary *r=readout(session.statePath);
    assert([r[@"PenPressureCurve"] isEqual:@"linear"]&&[r[@"PenBarrelButton"] isEqual:@"right-click"]);
    assert([r[@"PenEraser"] isEqual:@"erase"]&&[r[@"PenTilt"] boolValue]&&[r[@"PenHoverCursor"] boolValue]);
    set("PenPressureCurve",CFSTR("firm"));set("PenBarrelButton",CFSTR("middle-click"));set("PenEraser",CFSTR("undo"));
    set("PenTilt",kCFBooleanFalse);set("PenHoverCursor",kCFBooleanFalse);
    session.loadSettings();r=readout(session.statePath);
    assert([r[@"PenPressureCurve"] isEqual:@"firm"]&&[r[@"PenBarrelButton"] isEqual:@"middle-click"]);
    assert([r[@"PenEraser"] isEqual:@"undo"]&&![r[@"PenTilt"] boolValue]&&![r[@"PenHoverCursor"] boolValue]);
    assert([r[@"PenSettingsLoads"] intValue]==2);

    uint32_t sequence=0;uint8_t wire[BigSurfPen::reportSize];
    BigSurfTouch::Pen p{};p.id=12;p.range=p.hasPressure=p.hasTiltX=p.hasTiltY=true;
    p.x=20000;p.y=30000;p.tiltX=-30*65536;p.tiltY=45*65536;
    auto submit=[&]{BigSurfPen::encode(wire,p,++sequence,123,456);session.input(wire,sizeof(wire));};
    observed.clear();submit();expect({NSEventTypeTabletProximity});        // hover off: no pointer move
    assert(!(observed[0].caps&(NX_TABLET_CAPABILITY_TILTXMASK|NX_TABLET_CAPABILITY_TILTYMASK)));
    p.x=21000;submit();expect({NSEventTypeTabletProximity});assert(session.hoverDropped==2);
    observed.clear();p.tip=true;p.pressure=32768;submit();expect({NSEventTypeLeftMouseDown});
    const double firm=double(session.mapper.pressure(32768))/65535;
    assert(firm<0.2&&__builtin_fabs(observed[0].tabletPressure-firm)<0.0001);
    assert(observed[0].tilt.x==0&&observed[0].tilt.y==0);                // tilt off
    observed.clear();p.barrel=true;submit();expect({NSEventTypeOtherMouseDown});
    assert(observed[0].button==2&&observed[0].mask==5);                   // left + centre
    observed.clear();p.x=22000;submit();expect({NSEventTypeLeftMouseDragged});
    observed.clear();p.barrel=false;submit();expect({NSEventTypeOtherMouseUp});
    observed.clear();p.tip=false;p.pressure=0;submit();expect({NSEventTypeLeftMouseUp});
    r=readout(session.statePath);
    assert([r[@"PenStrokes"] intValue]==1&&[r[@"PenBarrelPresses"] intValue]==1&&[r[@"PenStrokePeakPressure"] intValue]==32768);
    assert([r[@"PenStrokePeakPressureMapped"] intValue]==session.mapper.pressure(32768));
    // Eraser end, undo: the eraser touches, nothing clicks, one Command-Z.
    observed.clear();keys.clear();p.invert=true;submit();p.tip=true;p.pressure=30000;submit();submit();
    for(auto &o:observed)assert(o.type!=NSEventTypeLeftMouseDown);
    assert(keys.size()==2&&keys[0].type==NSEventTypeKeyDown&&keys[1].type==NSEventTypeKeyUp);
    assert(keys[0].code==0x06&&keys[0].flags==NSEventModifierFlagCommand);
    assert([readout(session.statePath)[@"PenUndoKeys"] intValue]==1);
    // A changed mapping releases the pen under the old one: the centre button
    // held under middle-click goes up as the centre button, not the right.
    p.invert=false;p.tip=true;p.barrel=true;submit();
    observed.clear();set("PenBarrelButton",CFSTR("right-click"));set("PenHoverCursor",kCFBooleanTrue);session.loadSettings();
    expect({NSEventTypeLeftMouseUp,NSEventTypeOtherMouseUp,NSEventTypeTabletProximity});
    observed.clear();submit();expect({NSEventTypeTabletProximity,NSEventTypeLeftMouseDown,NSEventTypeRightMouseDown});
    observed.clear();p.tip=p.barrel=false;submit();expect({NSEventTypeLeftMouseUp,NSEventTypeRightMouseUp});
    observed.clear();p.x=23000;submit();expect({NSEventTypeMouseMoved});    // hover on again
    // An unknown value is ignored: the default applies.
    set("PenPressureCurve",CFSTR("hard"));session.loadSettings();
    assert([readout(session.statePath)[@"PenPressureCurve"] isEqual:@"linear"]);
    // #957 a custom curve from aced's four points: the stroke's posted pressure is
    // the curve's, the raw force rides in kCGTabletEventVendor1, and the state file
    // names the points in effect.
    set("PenPressureCurve",CFSTR("custom"));
    set("PenPressureCurvePoints",(__bridge CFArrayRef)@[@0.2,@0.6,@0.4,@0.9]);session.loadSettings();
    r=readout(session.statePath);
    assert([r[@"PenPressureCurve"] isEqual:@"custom"]&&[r[@"PenPressureCurvePoints"] isEqual:(@[@0.2,@0.6,@0.4,@0.9])]);
    {BigSurfPen::Mapper expected;BigSurfPen::Settings t;t.curve=BigSurfPen::Curve::Custom;t.points={.2,.6,.4,.9};expected.configure(t);
     observed.clear();p.tip=true;p.pressure=20000;submit();
     assert(observed.back().type==NSEventTypeLeftMouseDown&&observed.back().raw==20000);
     assert(__builtin_fabs(observed.back().tabletPressure-double(expected.pressure(20000))/65535)<0.0001);
     assert(expected.pressure(20000)>20000);
     observed.clear();p.tip=false;p.pressure=0;submit();assert(observed.back().raw==0);}
    // Points that are not four numbers in 0..1: the custom curve is linear.
    set("PenPressureCurvePoints",(__bridge CFArrayRef)@[@0.2,@1.6,@0.4,@0.9]);session.loadSettings();
    assert(session.mapper.identity&&[readout(session.statePath)[@"PenPressureCurvePoints"] isEqual:(@[@0,@0,@1,@1])]);
    set("PenPressureCurvePoints",(__bridge CFArrayRef)@[@0.2,@0.6]);session.loadSettings();assert(session.mapper.identity);
    observed.clear();CFRelease(session.source);CFRelease(domain);
    [[NSFileManager defaultManager] removeItemAtPath:[NSString stringWithUTF8String:dir] error:nil];
}
// #83: the posted-event readouts after one stroke with a barrel press and one
// eraser touch, under the default settings (tilt on, eraser erases).
static void postedReadoutChecks() {
    char dir[]="/tmp/bigsurf-pen83-XXXXXX";assert(mkdtemp(dir));
    std::string domainPath=std::string(dir)+"/org.bigsurf.pen-session";
    auto domain=CFStringCreateWithCString(kCFAllocatorDefault,domainPath.c_str(),kCFStringEncodingUTF8);
    Session session;session.dryRun=true;session.verifyEvent=verify;session.registryID=789;
    session.source=CGEventSourceCreate(kCGEventSourceStatePrivate);assert(session.source);
    session.domain=domain;session.statePath=std::string(dir)+"/bigsurf-pen-session.state.plist";
    session.loadSettings();
    uint32_t sequence=0;uint8_t wire[BigSurfPen::reportSize];
    BigSurfTouch::Pen p{};p.id=12;p.range=p.hasPressure=p.hasTiltX=p.hasTiltY=true;p.x=20000;p.y=30000;
    auto submit=[&]{BigSurfPen::encode(wire,p,++sequence,123,456);session.input(wire,sizeof(wire));};
    observed.clear();
    submit();p.x=20500;submit();                                           // hover, no tilt
    p.tip=true;p.pressure=8000;p.tiltX=10*65536;p.tiltY=-20*65536;submit();
    p.x=21000;p.pressure=30000;p.tiltX=-30*65536;p.tiltY=45*65536;submit(); // rising pressure and tilt
    p.barrel=true;submit();p.x=21500;submit();p.barrel=false;submit();
    p.x=22000;p.pressure=12000;p.tiltX=5*65536;p.tiltY=0;submit();
    p.tip=false;p.pressure=0;submit();p.range=false;submit();              // lift, leave
    p.range=p.invert=true;p.tiltX=p.tiltY=0;submit();                      // eraser end in range
    p.eraser=true;p.pressure=20000;submit();p.eraser=false;p.pressure=0;submit();
    p.range=p.invert=false;submit();
    // The readout agrees with what AppKit decoded from the posted events.
    unsigned enters=0,leaves=0,eraserEnters=0,eraserDowns=0,tilted=0;double tx=0,ty=0,peak=0;bool eraserTool=false;
    for(auto &o:observed) {
        if(o.type==NSEventTypeTabletProximity){if(o.entering){++enters;eraserTool=o.tool==NSPointingDeviceTypeEraser;eraserEnters+=eraserTool;}else ++leaves;continue;}
        if(o.tilt.x!=0||o.tilt.y!=0)++tilted;
        tx=std::max(tx,__builtin_fabs(o.tilt.x));ty=std::max(ty,__builtin_fabs(o.tilt.y));peak=std::max(peak,o.tabletPressure);
        if(o.type==NSEventTypeLeftMouseDown&&eraserTool)++eraserDowns;
    }
    NSDictionary *r=readout(session.statePath);
    assert([r[@"PenStrokes"] intValue]==2&&[r[@"PenBarrelPresses"] intValue]==1);
    assert([r[@"PenProximityEnters"] intValue]==2&&enters==2);
    assert([r[@"PenProximityLeaves"] intValue]==2&&leaves==2);
    assert([r[@"PenEraserProximityEnters"] intValue]==1&&eraserEnters==1);
    assert([r[@"PenEraserStrokes"] intValue]==1&&eraserDowns==1);
    assert([r[@"PenTiltPoints"] intValue]==int(tilted)&&tilted==7);
    assert(__builtin_fabs([r[@"PenTiltXPeak"] doubleValue]-1.0/3)<0.0001&&__builtin_fabs(tx-1.0/3)<0.0001);
    assert(__builtin_fabs([r[@"PenTiltYPeak"] doubleValue]-0.5)<0.0001&&__builtin_fabs(ty-0.5)<0.0001);
    assert([r[@"PenPressurePeakPosted"] intValue]==30000&&__builtin_fabs(peak-30000.0/65535)<0.0001);
    assert([r[@"PenPressurePoints"] intValue]==7);
    assert([r[@"PenStrokePeakPressure"] intValue]==20000);                 // the last stroke: the eraser touch
    observed.clear();CFRelease(session.source);CFRelease(domain);
    [[NSFileManager defaultManager] removeItemAtPath:[NSString stringWithUTF8String:dir] error:nil];
}
// #805 a stylus report sequence as the kernel bridge carries it, with the kernel's
// first tablet pointer ID (0): every point is a tablet-point mouse event whose
// pressure rises with force under each curve, the device ID matches the
// proximity's, the eraser end arrives as eraser proximity, and the readout
// separates tablet delivery from plain mouse delivery.
static void tabletDeliveryChecks() {
    for(const char *curve:{"linear","soft","firm"}) {
        char dir[]="/tmp/bigsurf-pen805-XXXXXX";assert(mkdtemp(dir));
        std::string domainPath=std::string(dir)+"/org.bigsurf.pen-session";
        auto domain=CFStringCreateWithCString(kCFAllocatorDefault,domainPath.c_str(),kCFStringEncodingUTF8);
        auto name=CFStringCreateWithCString(kCFAllocatorDefault,curve,kCFStringEncodingUTF8);
        CFPreferencesSetValue(CFSTR("PenPressureCurve"),name,domain,kCFPreferencesCurrentUser,kCFPreferencesAnyHost);CFRelease(name);
        assert(CFPreferencesSynchronize(domain,kCFPreferencesCurrentUser,kCFPreferencesAnyHost));
        Session session;session.dryRun=true;session.verifyEvent=verify;session.registryID=789;
        session.source=CGEventSourceCreate(kCGEventSourceStatePrivate);assert(session.source);
        session.domain=domain;session.statePath=std::string(dir)+"/bigsurf-pen-session.state.plist";
        session.loadSettings();
        uint32_t sequence=0;uint8_t wire[BigSurfPen::reportSize];
        BigSurfTouch::Pen p{};p.id=3;p.range=p.hasPressure=p.hasTiltX=p.hasTiltY=true;p.x=10000;p.y=10000;
        auto submit=[&]{BigSurfPen::encode(wire,p,++sequence,0,456);session.input(wire,sizeof(wire));};
        observed.clear();submit();
        p.tip=true;p.tiltX=20*65536;p.tiltY=-10*65536;
        for(int32_t force:{2000,9000,20000,35000,52000,65535}){p.pressure=force;p.x+=200;submit();}
        p.tip=false;p.pressure=0;submit();p.range=false;submit();
        p.range=p.invert=true;p.tiltX=p.tiltY=0;submit();p.eraser=true;p.pressure=30000;submit();
        p.eraser=false;p.pressure=0;submit();p.range=p.invert=false;submit();
        double last=0;unsigned contact=0;bool eraserSeen=false;
        for(auto &o:observed) {
            assert(o.device==BigSurfPen::quartzDeviceID(0)&&o.device!=0);
            if(o.type==NSEventTypeTabletProximity){if(o.entering&&o.tool==NSPointingDeviceTypeEraser)eraserSeen=true;continue;}
            if(o.type==NSEventTypeLeftMouseDragged&&!eraserSeen){assert(o.pressure>last);last=o.pressure;++contact;
                assert(o.tilt.x>0&&o.tilt.y>0);}
        }
        assert(contact==5&&last>0.99&&eraserSeen);
        NSDictionary *r=readout(session.statePath);
        assert([r[@"PenPlainMouseEvents"] intValue]==0);
        assert([r[@"PenTabletPoints"] intValue]==int(observed.size())-4&&[r[@"PenProximityEvents"] intValue]==4);
        assert([r[@"PenTabletDeviceID"] intValue]==0x4000&&[r[@"PenLastVendorPointerType"] intValue]==0x80a);
        assert([r[@"PenLastPointerType"] isEqual:@"eraser"]);
        assert([r[@"PenLastContactPressure"] doubleValue]>0);
        observed.clear();CFRelease(session.source);CFRelease(domain);
        [[NSFileManager defaultManager] removeItemAtPath:[NSString stringWithUTF8String:dir] error:nil];
    }
}
// Session::input must post every hardware point of a curved contact in order. The
// automatic-flags sentinel keeps this main-run-loop path free of a synchronous
// WindowServer state query while WindowServer supplies the modifiers at post time.
static void polygonCadenceChecks() {
    Session session;session.dryRun=true;session.verifyEvent=verify;session.registryID=789;
    session.source=CGEventSourceCreate(kCGEventSourceStatePrivate);assert(session.source);
    uint32_t sequence=0;uint8_t wire[BigSurfPen::reportSize];
    BigSurfTouch::Pen p{};p.id=12;p.range=p.hasPressure=true;p.x=9000;p.y=30000;p.pressure=20000;
    auto submit=[&](CGEventTimestamp timestamp){BigSurfPen::encode(wire,p,++sequence,123,456);session.input(wire,sizeof(wire),timestamp);};
    submit(1000000);p.tip=true;submit(1100000);observed.clear();
    const int32_t x[]={10500,12500,15000,18000,21500};
    const int32_t y[]={28500,25000,19500,13500,9000};
    for(unsigned i=0;i<5;i++){p.x=x[i];p.y=y[i];submit(1200000+i*100000);}
    assert(observed.size()==5);
    for(unsigned i=0;i<observed.size();i++) {
        const auto &event=observed[i];
        assert(event.type==NSEventTypeLeftMouseDragged&&event.absoluteX==x[i]&&event.absoluteY==y[i]);
        assert(event.timestamp==1200000+i*100000);
        assert(event.flags==CGEventFlags(UINT32_MAX));
        assert(event.flags&kCGEventFlagMaskNonCoalesced);
        assert(event.mask==1&&event.button==0&&event.clicks==1&&event.eventNumber==0);
    }
    observed.clear();CFRelease(session.source);
}
// Production Session::input, loadSettings, and writeState simulating OneNote
// canvas frontmost, another app or OneNote popup open, and non-erase PenEraser
// policies.
static void oneNoteEraserRestoreChecks() {
    static bool frontmostOnEnter=false,frontmostOnLeave=false;
    static unsigned frontmostCalls=0;
    auto runCycle=[&](const char *eraserSetting,bool enterFrontmost,bool leaveFrontmost,bool instantaneousFlip) {
        char dir[]="/tmp/bigsurf-pen-onenote-XXXXXX";assert(mkdtemp(dir));
        std::string domainPath=std::string(dir)+"/org.bigsurf.pen-session";
        auto domain=CFStringCreateWithCString(kCFAllocatorDefault,domainPath.c_str(),kCFStringEncodingUTF8);
        auto value=CFStringCreateWithCString(kCFAllocatorDefault,eraserSetting,kCFStringEncodingUTF8);
        CFPreferencesSetValue(CFSTR("PenEraser"),value,domain,kCFPreferencesCurrentUser,kCFPreferencesAnyHost);CFRelease(value);
        assert(CFPreferencesSynchronize(domain,kCFPreferencesCurrentUser,kCFPreferencesAnyHost));
        frontmostOnEnter=enterFrontmost;frontmostOnLeave=leaveFrontmost;frontmostCalls=0;
        Session session;session.dryRun=true;session.verifyEvent=verify;session.verifyKey=verifyKey;session.registryID=789;
        session.source=CGEventSourceCreate(kCGEventSourceStatePrivate);assert(session.source);
        session.domain=domain;session.statePath=std::string(dir)+"/bigsurf-pen-session.state.plist";
        session.isOneNoteCanvasFrontmost=[](){++frontmostCalls;return frontmostCalls==1?frontmostOnEnter:frontmostOnLeave;};
        session.loadSettings();
        uint32_t sequence=0;uint8_t wire[BigSurfPen::reportSize];
        BigSurfTouch::Pen p{};p.id=12;p.range=p.hasPressure=true;p.x=20000;p.y=30000;
        auto submit=[&]{BigSurfPen::encode(wire,p,++sequence,123,456);session.input(wire,sizeof(wire));};
        observed.clear();keys.clear();
        submit();p.tip=true;p.pressure=20000;submit();p.x=20500;submit();p.tip=false;p.pressure=0;submit();
        p.range=false;submit();                                           // Pen leave
        p.range=p.invert=true;submit();                                   // Eraser enter
        p.x=21000;submit();p.eraser=true;p.pressure=24000;submit();p.x=21500;submit();p.eraser=false;p.pressure=0;submit();
        if(!instantaneousFlip){p.range=p.invert=false;submit();}           // Eraser leave
        p.range=true;p.invert=false;submit();                             // Pen enter
        NSDictionary *r=readout(session.statePath);
        CFRelease(session.source);CFRelease(domain);
        [[NSFileManager defaultManager] removeItemAtPath:[NSString stringWithUTF8String:dir] error:nil];
        return r;
    };
    for(bool instantaneous:{false,true}) {
        NSDictionary *r=runCycle("erase",true,true,instantaneous);
        assert(frontmostCalls==2);
        assert(keys.size()==2&&keys[0].type==NSEventTypeKeyDown&&keys[1].type==NSEventTypeKeyUp);
        assert(keys[0].code==0x35&&keys[0].flags==0&&keys[1].code==0x35&&keys[1].flags==0);
        assert(keys[0].observedIndex==keys[1].observedIndex&&keys[0].observedIndex>0&&keys[0].observedIndex<observed.size());
        const auto &beforeEsc=observed[keys[0].observedIndex-1];
        const auto &afterEsc=observed[keys[0].observedIndex];
        assert(beforeEsc.type==NSEventTypeTabletProximity&&!beforeEsc.entering&&beforeEsc.tool==NSPointingDeviceTypeEraser);
        assert(afterEsc.type==NSEventTypeTabletProximity&&afterEsc.entering&&afterEsc.tool==NSPointingDeviceTypePen);
        assert([r[@"PenOneNoteEraserResets"] intValue]==1);
    }
    // Other app frontmost or OneNote menu/popup opened before eraser leave: no Escape.
    for(bool enterFrontmost:{false,true}) {
        NSDictionary *r=runCycle("erase",enterFrontmost,false,false);
        assert(keys.empty()&&[r[@"PenOneNoteEraserResets"] intValue]==0);
        assert(frontmostCalls==(enterFrontmost?2u:1u));
    }
    // Non-erase PenEraser policies never emit Escape or query OneNote frontmost state.
    {
        NSDictionary *r=runCycle("undo",true,true,false);
        assert(frontmostCalls==0&&[r[@"PenOneNoteEraserResets"] intValue]==0&&[r[@"PenUndoKeys"] intValue]==1);
        assert(keys.size()==2&&keys[0].code==0x06&&keys[1].code==0x06);
    }
    {
        NSDictionary *r=runCycle("none",true,true,false);
        assert(frontmostCalls==0&&keys.empty()&&[r[@"PenOneNoteEraserResets"] intValue]==0);
    }
    observed.clear();keys.clear();
}
int main() {
    @autoreleasepool {
        Session session;session.dryRun=true;session.verifyEvent=verify;session.registryID=789;
        session.source=CGEventSourceCreate(kCGEventSourceStatePrivate);assert(session.source);
        uint32_t sequence=0;uint8_t wire[BigSurfPen::reportSize];
        BigSurfTouch::Pen p{};p.id=12;p.range=p.hasPressure=p.hasTiltX=p.hasTiltY=true;
        p.x=20000;p.y=30000;p.tiltX=-30*65536;p.tiltY=45*65536;
        auto submit=[&]{BigSurfPen::encode(wire,p,++sequence,123,456);session.input(wire,sizeof(wire));};
        submit();expect({NSEventTypeTabletProximity,NSEventTypeMouseMoved});
        assert(observed[0].entering&&observed[0].tool==NSPointingDeviceTypePen);
        assert(__builtin_fabs(observed[1].tilt.x+1.0/3)<0.0001&&__builtin_fabs(observed[1].tilt.y+0.5)<0.0001);
        observed.clear();p.tip=true;p.pressure=32768;submit();expect({NSEventTypeLeftMouseDown});
        assert(observed[0].mask==1&&__builtin_fabs(observed[0].pressure-0.5)<=1.0/255);
        assert(__builtin_fabs(observed[0].tabletPressure-32768.0/65535)<0.0001);
        observed.clear();p.pressure=49152;submit();expect({NSEventTypeLeftMouseDragged});
        assert(__builtin_fabs(observed[0].pressure-0.75)<=1.0/255); // stationary pressure survives AppKit
        observed.clear();submit();assert(observed.empty());
        p.barrel=true;submit();expect({NSEventTypeRightMouseDown});assert(observed[0].mask==3);
        observed.clear();p.invert=p.eraser=true;submit();
        expect({NSEventTypeLeftMouseUp,NSEventTypeRightMouseUp,NSEventTypeTabletProximity,
                NSEventTypeTabletProximity,NSEventTypeLeftMouseDown,NSEventTypeRightMouseDown});
        assert(observed[0].mask==2&&observed[1].mask==0&&observed[0].pressure==0);
        assert(!observed[2].entering&&observed[2].tool==NSPointingDeviceTypePen);
        assert(observed[3].entering&&observed[3].tool==NSPointingDeviceTypeEraser);
        observed.clear();sequence++;submit(); // transport gap releases old state before resuming
        expect({NSEventTypeLeftMouseUp,NSEventTypeRightMouseUp,NSEventTypeTabletProximity,
                NSEventTypeTabletProximity,NSEventTypeLeftMouseDown,NSEventTypeRightMouseDown});
        observed.clear();wire[31]=1;session.input(wire,sizeof(wire));
        expect({NSEventTypeLeftMouseUp,NSEventTypeRightMouseUp,NSEventTypeTabletProximity});
        assert(observed[2].tool==NSPointingDeviceTypeEraser&&!observed[2].entering);
        observed.clear();session.release();assert(observed.empty());
        p.tip=p.barrel=p.eraser=p.invert=false;p.pressure=0;p.hasTiltY=false;
        submit();expect({NSEventTypeTabletProximity,NSEventTypeMouseMoved});
        observed.clear();p.range=false;submit();expect({NSEventTypeTabletProximity});
        CFRelease(session.source);
        observed.clear();settingsChecks();
        postedReadoutChecks();
        tabletDeliveryChecks();
        polygonCadenceChecks();
        oneNoteEraserRestoreChecks();
    }
    std::puts("PASS AppKit consumer (and #641 settings: preferences load and readout, firm curve, middle-click barrel, eraser undo, tilt and hover off, release on a mapping change; #957 custom curve points, #956 the raw force in vendor field 1): pressure, signed tilt, IDs/capabilities, embedded tablet subtype, pen/eraser ordering, report gaps and neutral releases; no HID opened or events posted");
}
