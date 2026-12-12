// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "TouchFrames.hpp"
#include "../../SAMClients/CallbackHandoff.hpp"
#include "NativePen.hpp"
#include "PenCadence.hpp"
#include "NativeTouch.hpp"
#include "TrackpadTouch.hpp"
#include "TouchGestures.hpp"
#include <IOKit/hid/IOHIDInterface.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOLocks.h>
class BigSurfTouchAdapter : public IOService {
    OSDeclareDefaultStructors(BigSurfTouchAdapter);
    using super=IOService;
    struct Queued {AbsoluteTime time;UInt32 length,epoch;UInt8 bytes[4096];};
    static constexpr unsigned queueSize=16;
    Queued *queue=nullptr;
    unsigned head=0,count=0;UInt32 epoch=0;
    bool touchStarted=false,bridgeStarted=false,tabletStarted=false;
    bool lost=false,available=false,running=false,opened=false;
    IOLock *queueLock=nullptr;
    BigSurfSAM::CallbackHandoff callbacks;
    IOHIDInterface *interface=nullptr;
    IOService *transport=nullptr;
    IONotifier *interest=nullptr;
    IOWorkLoop *loop=nullptr;
    IOCommandGate *gate=nullptr;
    IOInterruptEventSource *signal=nullptr;
    IOTimerEventSource *timer=nullptr;
    IOTimerEventSource *gestureTimer=nullptr;
    BigSurfNativeTouch *touch=nullptr;
    BigSurfTouchBridge *bridge=nullptr;
    BigSurfNativePen *tablet=nullptr;
    BigSurfTouch::Descriptor descriptor{};
    BigSurfTouch::Frames frames{};
    BigSurfTouch::Gestures gestures{};
    // #972 the rows of a TouchBindings write while they are parsed and checked, under the
    // gate: 255 rows are 4 KB, too much for the stack.
    BigSurfTouch::BindingRow bindingScratch[BigSurfTouch::maxBindingRows]{};
    BigSurfTouch::Pen lastPen{};
    BigSurfTouch::PenHandoff penHandoff{};UInt32 publishedHandoffs=0;
    BigSurfPen::Cadence penScanGaps{},penHidGaps{},penQueueAges{};
    uint64_t penHidTime=0;
    UInt32 penScan=0,penReports=0,penContactReports=0;
    uint8_t penScanBits=0;
    bool penContact=false;
    UInt32 accepted=0,rejected=0,overflows=0,releases=0,staleReleases=0;
    UInt32 partialPackets=0;
    // #474: the display wrangler's power state, written by its PM interest
    // callback and read on the work loop before each frame.
    IONotifier *wranglerMatch=nullptr,*wranglerInterest=nullptr;
    BigSurfTouch::DisplayPower display{};
    static bool wranglerPublished(void *,void *,IOService *,IONotifier *);
    static IOReturn wranglerMessage(void *,void *,UInt32,IOService *,void *,vm_size_t);
    static void report(OSObject *,AbsoluteTime,IOMemoryDescriptor *,IOHIDReportType,UInt32,void *);
    static IOReturn availability(void *,void *,UInt32,IOService *,void *,vm_size_t);
    static void drain(OSObject *,IOInterruptEventSource *,int);
    static void expired(OSObject *,IOTimerEventSource *);
    static void gestureExpired(OSObject *,IOTimerEventSource *);
    void consume();
    void releaseInput(AbsoluteTime,bool transportLoss=true);
    void applyGesture(const BigSurfTouch::GestureOutput &,AbsoluteTime);
    void cancelTouch(AbsoluteTime);
    void publishTouch();
    void publishDisplay();
    void emitPen(BigSurfTouch::Pen,AbsoluteTime);
    void measurePen(const BigSurfTouch::Packet &,AbsoluteTime);
    void publishPenCadence();
    void cleanup();
    IOReturn setBindings(OSDictionary *);
public:
    bool prepare(IOService *);
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn setProperties(OSObject *) override;
};
