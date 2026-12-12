// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "PenWire.hpp"
namespace BigSurfPen {
enum class Event { Enter, Leave, LeftDown, LeftUp, RightDown, RightUp, Move };
struct Events {
    BigSurfTouch::Pen previous{};
    static bool left(const BigSurfTouch::Pen &p){return p.range&&(p.tip||p.eraser);}
    static bool right(const BigSurfTouch::Pen &p){return p.range&&p.barrel;}
    static bool eraser(const BigSurfTouch::Pen &p){return p.invert||p.eraser;}
    static bool sameTool(const BigSurfTouch::Pen &a,const BigSurfTouch::Pen &b) {
        return a.id==b.id&&eraser(a)==eraser(b)&&a.hasPressure==b.hasPressure&&
            a.hasTiltX==b.hasTiltX&&a.hasTiltY==b.hasTiltY;
    }
    static bool sameSample(const BigSurfTouch::Pen &a,const BigSurfTouch::Pen &b) {
        return sameTool(a,b)&&a.range==b.range&&left(a)==left(b)&&right(a)==right(b)&&
            a.x==b.x&&a.y==b.y&&a.pressure==b.pressure&&a.tiltX==b.tiltX&&a.tiltY==b.tiltY;
    }
    template<class Send> void release(Send send) {
        auto neutral=previous;neutral.range=false;accept(neutral,send);
    }
    template<class Send> void accept(BigSurfTouch::Pen p,Send send) {
        // Wacom's NSEvent contract: enter before down, up before leave. Keep
        // each intermediate button mask accurate when both buttons transition.
        if(previous.range&&(!p.range||!sameTool(p,previous))) {
            auto neutral=previous;neutral.invert=eraser(previous);
            neutral.tip=neutral.eraser=false;neutral.pressure=0;
            if(left(previous))send(Event::LeftUp,neutral);
            neutral.barrel=false;
            if(right(previous))send(Event::RightUp,neutral);
            neutral.range=false;send(Event::Leave,neutral);previous=BigSurfTouch::Pen{};
        }
        if(!p.range||sameSample(p,previous))return;
        if(!previous.range)send(Event::Enter,p);
        bool edge=false;
        if(left(p)!=left(previous)) {
            auto state=p;state.barrel=right(previous);
            send(left(p)?Event::LeftDown:Event::LeftUp,state);edge=true;
        }
        if(right(p)!=right(previous)) {
            send(right(p)?Event::RightDown:Event::RightUp,p);edge=true;
        }
        // The default cursor mode embeds tablet fields in ONE mouse event.
        // No parallel standalone tablet-point stream or extra drag on tip-down.
        // A stationary pressure/tilt change still emits an event for drawing.
        if(!edge)send(Event::Move,p);
        previous=p;
    }
};
// Follow the pinned OpenTabletDriver macOS sign conversion. Keep wire tilt
// unchanged; validate the Elan physical four-direction pose on the Surface.
inline double quartzTiltX(int32_t fixedDegrees){return double(fixedDegrees)/(90*65536);}
inline double quartzTiltY(int32_t fixedDegrees){return -double(fixedDegrees)/(90*65536);}
// #805 the tablet device ID Quartz consumers key on. The kernel takes it from
// IOHITabletPointer::generateDeviceID(), a counter that starts at 0, so the first
// tablet pointer on the system is 0; Adobe software and Qt need a non-zero ID to
// map the point events to the proximity's capabilities (OpenTabletDriver's
// MacOSVirtualMouse makes the same point). 0x4000 keeps it clear of the kernel's
// small counter values and of the 0x8000 system tablet IDs.
inline uint16_t quartzDeviceID(uint16_t kernelDeviceID){return uint16_t(0x4000|kernelDeviceID);}
// Wacom vendor pointer types (Wacom developer guide, as OpenTabletDriver posts
// them): 0x802 general pen, 0x80a its eraser end (bit 3 marks an eraser, as
// Linux wacom_intuos_get_tool_type reads it).
constexpr uint16_t vendorPen=0x802,vendorEraser=0x80a;
}
