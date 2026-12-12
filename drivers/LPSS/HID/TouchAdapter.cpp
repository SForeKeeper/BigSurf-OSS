// SPDX-License-Identifier: GPL-3.0-or-later
#include "TouchAdapter.hpp"
#include "TouchBindingsRegistry.hpp"
#include <IOKit/IOMessage.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
OSDefineMetaClassAndStructors(BigSurfTouchAdapter,IOService);
static constexpr UInt32 availabilityMessage=iokit_vendor_specific_msg(0x584);
// #79 BigSurfTouchShellMessage, as userspace/BigSurfTouch/ShellActions.swift.
static constexpr UInt32 shellMessage=iokit_vendor_specific_msg(0x585);
// A5 BigSurfTouchBindingMessage, as userspace/BigSurfTouch/BindingPolicy.swift: a
// custom table's agent row fired; the argument is the 64-bit word (bindingWord).
static constexpr UInt32 bindingMessage=iokit_vendor_specific_msg(0x586);
void BigSurfTouchAdapter::report(OSObject *owner,AbsoluteTime time,IOMemoryDescriptor *data,IOHIDReportType type,UInt32,void *) {
    auto self=static_cast<BigSurfTouchAdapter *>(owner);
    if(!self->callbacks.enter())return;
    IOLockLock(self->queueLock);
    if(type==kIOHIDReportTypeInput&&self->available) {
        size_t length=data?data->getLength():0;
        if(!length||length>4096||self->count==queueSize) {
            self->lost=true;self->head=self->count=0;++self->epoch;++self->overflows;
        } else {
            auto &entry=self->queue[(self->head+self->count)%queueSize];
            entry.time=time;entry.length=UInt32(length);entry.epoch=self->epoch;
            if(data->readBytes(0,entry.bytes,length)==length)++self->count;
            else {self->lost=true;self->head=self->count=0;++self->epoch;}
        }
        self->signal->interruptOccurred(nullptr,nullptr,0);
    }
    IOLockUnlock(self->queueLock);self->callbacks.leave();
}
IOReturn BigSurfTouchAdapter::availability(void *target,void *,UInt32 message,IOService *service,void *,vm_size_t) {
    auto self=static_cast<BigSurfTouchAdapter *>(target);
    if(message!=availabilityMessage&&message!=kIOMessageServiceIsTerminated)return kIOReturnSuccess;
    if(!self->callbacks.enter())return kIOReturnSuccess;
    IOLockLock(self->queueLock);
    self->available=message==availabilityMessage&&service->getProperty("BigSurfInputAvailable")==kOSBooleanTrue;
    self->head=self->count=0;self->lost=true;++self->epoch;
    self->signal->interruptOccurred(nullptr,nullptr,0);
    IOLockUnlock(self->queueLock);self->callbacks.leave();return kIOReturnSuccess;
}
void BigSurfTouchAdapter::emitPen(BigSurfTouch::Pen raw,AbsoluteTime time) {
    const auto pen=BigSurfTouch::rotatePen(raw,gestures.wanted.rotation);
    if(tablet)tablet->emit(pen,time);
    if(touch)switch(penHandoff.route(tablet&&tablet->helperOpen(),pen)) {
    case BigSurfTouch::PenRoute::Kernel:touch->emitPen(pen,time);break;
    case BigSurfTouch::PenRoute::Release:touch->emitPen(BigSurfTouch::Pen{},time);break;
    case BigSurfTouch::PenRoute::Helper:break;
    }
    if(penHandoff.handoffs!=publishedHandoffs){publishedHandoffs=penHandoff.handoffs;setProperty("PenHandoffs",publishedHandoffs,32);}
    lastPen=raw;
}
static uint64_t nanoseconds(AbsoluteTime time){uint64_t ns;absolutetime_to_nanoseconds(time,&ns);return ns;}
void BigSurfTouchAdapter::measurePen(const BigSurfTouch::Packet &packet,AbsoluteTime time) {
    ++penReports;
    const bool contact=packet.pen.range&&packet.pen.tip;
    if(contact) {
        ++penContactReports;
        const uint64_t received=nanoseconds(time);
        AbsoluteTime now;clock_get_uptime(&now);
        const uint64_t consumed=nanoseconds(now);
        if(received&&consumed>=received)penQueueAges.add(consumed-received);
        if(penContact) {
            if(received&&penHidTime&&received>=penHidTime)penHidGaps.add(received-penHidTime);
            if(packet.hasScan&&packet.scanBits&&packet.scanBits==penScanBits) {
                const uint32_t mask=UINT32_MAX>>(32-penScanBits);
                penScanGaps.add((packet.scan-penScan)&mask);
            }
        }
        penScan=packet.scan;penScanBits=packet.hasScan?packet.scanBits:0;penHidTime=received;
    } else if(penContact) publishPenCadence();
    penContact=contact;
}
void BigSurfTouchAdapter::publishPenCadence() {
    setProperty("PenReports",penReports,32);
    setProperty("PenContactReports",penContactReports,32);
    setProperty("PenScanIntervals",penScanGaps.count,64);
    setProperty("PenScanTicksTotal",penScanGaps.total,64);
    setProperty("PenScanTicksMax",penScanGaps.maximum,64);
    setProperty("PenScanIntervalsZero",penScanGaps.zeros,64);
    setProperty("PenHidIntervals",penHidGaps.count,64);
    setProperty("PenHidIntervalNsTotal",penHidGaps.total,64);
    setProperty("PenHidIntervalNsMax",penHidGaps.maximum,64);
    setProperty("PenHidIntervalsZero",penHidGaps.zeros,64);
    setProperty("PenAdapterQueueAgeNsMax",penQueueAges.maximum,64);
}
void BigSurfTouchAdapter::applyGesture(const BigSurfTouch::GestureOutput &out,AbsoluteTime time) {
    // Pointer events precede the trackpad hand-off so a gesture is anchored at the touch.
    if(touch)gestures.counters.directPointerEvents+=out.pointerCount;
    for(unsigned i=0;i<out.pointerCount;i++)if(touch)touch->emitOutput(out.pointer[i],time);
    if(out.trackpad&&bridge)bridge->emit(out.trackpadFrame,time,out.trackpadTap);
    // #79 shell actions the user agent performs (Control Center, launcher, last app):
    // an interest message to its IOServiceAddInterestNotification, argument the action.
    if(out.shell!=BigSurfTouch::ShellAction::None)messageClients(shellMessage,reinterpret_cast<void *>(uintptr_t(out.shell)));
    if(out.binding)messageClients(bindingMessage,reinterpret_cast<void *>(uintptr_t(out.binding)));
    if(!gestureTimer)return;
    if(!out.deadline){gestureTimer->cancelTimeout();return;}
    AbsoluteTime when;nanoseconds_to_absolutetime(out.deadline,&when);
    gestureTimer->wakeAtTime(when);
}
void BigSurfTouchAdapter::cancelTouch(AbsoluteTime time) {
    applyGesture(gestures.cancel(),time);
    if(touch)touch->cancelOutput(time);
}
void BigSurfTouchAdapter::publishTouch() {
    struct Sink {
        BigSurfTouchAdapter *self;
        void text(const char *key,const char *value){self->setProperty(key,value);}
        void number(const char *key,unsigned long long value,unsigned bits){self->setProperty(key,value,bits);}
    } sink{this};
    BigSurfTouch::publishGestures(gestures,sink);
    // #688 touch pointer events the pen helper posted at the panel's global point.
    if(touch){setProperty("TouchPointerHelperEvents",touch->pointerEventsViaHelper(),32);
        setProperty("TouchPointerRoute",touch->pointerRouteHelper()?"helper":"kernel");
        setProperty("TouchPointerRouteFallbacks",touch->pointerRouteFallbacks(),32);}
    publishDisplay();
}
// Called from the wrangler's PM callbacks as well as the work loop: setProperty takes
// the registry's own lock, and this touches nothing the work loop owns.
void BigSurfTouchAdapter::publishDisplay() {
    struct Sink {
        BigSurfTouchAdapter *self;
        void flag(const char *key,bool value){self->setProperty(key,value);}
        void number(const char *key,UInt32 value){self->setProperty(key,value,32);}
    } sink{this};
    display.publish(sink);
}
IOReturn BigSurfTouchAdapter::wranglerMessage(void *target,void *,UInt32 message,IOService *,void *argument,vm_size_t) {
    if((message!=kIOMessageDeviceWillPowerOff&&message!=kIOMessageDeviceHasPoweredOn)||!argument)return kIOReturnSuccess;
    auto self=static_cast<BigSurfTouchAdapter *>(target);
    auto params=static_cast<IOPowerStateChangeNotification *>(argument);
    // kIOReturnSuccess with the returnValue PM preset to 0 acknowledges at once.
    if(self->display.set(UInt32(params->stateNumber)))self->publishDisplay();
    return kIOReturnSuccess;
}
bool BigSurfTouchAdapter::wranglerPublished(void *target,void *,IOService *wrangler,IONotifier *) {
    auto self=static_cast<BigSurfTouchAdapter *>(target);
    if(self->wranglerInterest)return true;
    self->wranglerInterest=wrangler->registerInterest(gIOGeneralInterest,wranglerMessage,self,nullptr);
    if(self->wranglerInterest) {
        // Published even when equal to the initial value: the key must exist with the real state.
        self->display.set(wrangler->getPowerState());self->publishDisplay();
    }
    return true;
}
// The driver settings BigSurfTouchAdapter takes; each value is a string.
static const char *const settingKeys[]={"TouchOneFingerDrag","TouchMode","TouchEdgeSwipes",
    "TouchTrackpadGestures","TouchShellGestures","TouchProfile","TouchRotation"};
// A5 a custom binding table: TouchBindings (array of row dictionaries, empty for
// the preset's table) with its TouchBindingsGeneration, the two alone in the
// dictionary, or with TouchBindingsOverlap as the third (#972: the edges whose zones
// may overlap, bit Where-1; absent, none). Parsed into bindingScratch, checked and
// taken under the gate; a refusal keeps the table in force and counts in
// TouchBindingsRejected.
IOReturn BigSurfTouchAdapter::setBindings(OSDictionary *dict) {
    auto generation=OSDynamicCast(OSNumber,dict->getObject("TouchBindingsGeneration"));
    auto overlapObject=dict->getObject("TouchBindingsOverlap");
    auto overlap=OSDynamicCast(OSNumber,overlapObject);
    if(dict->getCount()!=(overlapObject?3u:2u)||!generation||generation->unsigned64BitValue()>0xffff||
       (overlapObject&&(!overlap||overlap->unsigned64BitValue()>BigSurfTouch::allEdges)))return kIOReturnBadArgument;
    if(!gate)return kIOReturnNotReady;
    const uintptr_t word=uintptr_t(generation->unsigned64BitValue())|uintptr_t(overlap?overlap->unsigned64BitValue():0)<<16;
    return gate->runAction([](OSObject *owner,void *arg0,void *arg1,void *,void *)->IOReturn {
        auto self=static_cast<BigSurfTouchAdapter *>(owner);
        const uintptr_t word=reinterpret_cast<uintptr_t>(arg1);unsigned count=0;
        const bool ok=BigSurfTouch::parseBindings(static_cast<OSObject *>(arg0),self->bindingScratch,count)&&
            self->gestures.setBindings(self->bindingScratch,count,uint16_t(word),uint8_t(word>>16));
        if(ok)BigSurfTouch::publishBindings(self,self->gestures.custom);else ++self->gestures.counters.bindingsRejected;
        self->publishTouch();return ok?kIOReturnSuccess:kIOReturnBadArgument;
    },dict->getObject("TouchBindings"),reinterpret_cast<void *>(word));
}
IOReturn BigSurfTouchAdapter::setProperties(OSObject *properties) {
    // #78/#640: one setting, alone in its dictionary, from an administrator or the
    // console user (as SurfaceHIDDriver's settings). It applies from the next touch.
    auto dict=OSDynamicCast(OSDictionary,properties);
    if(dict&&dict->getObject("TouchBindings")) {
        if(IOUserClient::clientHasPrivilege(current_task(),kIOClientPrivilegeAdministrator)!=kIOReturnSuccess&&
           IOUserClient::clientHasPrivilege(current_task(),"console")!=kIOReturnSuccess)return kIOReturnNotPrivileged;
        return setBindings(dict);
    }
    const char *key=nullptr;
    if(dict)for(auto k:settingKeys)if(dict->getObject(k)){key=k;break;}
    if(!key)return super::setProperties(properties);
    if(IOUserClient::clientHasPrivilege(current_task(),kIOClientPrivilegeAdministrator)!=kIOReturnSuccess&&
       IOUserClient::clientHasPrivilege(current_task(),"console")!=kIOReturnSuccess)return kIOReturnNotPrivileged;
    auto value=OSDynamicCast(OSString,dict->getObject(key));
    if(!value||dict->getCount()!=1)return kIOReturnBadArgument;
    if(!gate)return kIOReturnNotReady;
    struct Change{const char *key,*value;} change{key,value->getCStringNoCopy()};
    return gate->runAction([](OSObject *owner,void *arg,void *,void *,void *)->IOReturn {
        auto self=static_cast<BigSurfTouchAdapter *>(owner);auto c=static_cast<Change *>(arg);
        if(!BigSurfTouch::applySetting(self->gestures.wanted,self->gestures.requested,c->key,c->value))return kIOReturnBadArgument;
        self->publishTouch();return kIOReturnSuccess;
    },&change);
}
void BigSurfTouchAdapter::releaseInput(AbsoluteTime time,bool transportLoss) {
    if(penContact){penContact=false;publishPenCadence();}
    bool penWasNear=frames.penInRange;
    timer->cancelTimeout();partialPackets=0;
    cancelTouch(time);
    frames.reset();
    if(!transportLoss)frames.penInRange=penWasNear;
    if(lastPen.range){auto neutral=lastPen;neutral.range=false;emitPen(neutral,time);}
    lastPen=BigSurfTouch::Pen{};++releases;
}
void BigSurfTouchAdapter::consume() {
    if(!running)return;
    // Report buffer is heap allocated; keep the kernel stack bounded.
    auto entry=static_cast<Queued *>(IOMalloc(sizeof(Queued)));
    if(!entry){AbsoluteTime now;clock_get_uptime(&now);releaseInput(now);return;}
    for(;;) {
        IOLockLock(queueLock);bool invalidate=lost;lost=false;
        bool have=count!=0;
        if(have){*entry=queue[head];head=(head+1)%queueSize;--count;}
        IOLockUnlock(queueLock);
        if(invalidate){AbsoluteTime now;clock_get_uptime(&now);releaseInput(now);}
        if(!have)break;
        IOLockLock(queueLock);bool stale=entry->epoch!=epoch;IOLockUnlock(queueLock);
        if(stale)continue;
        if(!descriptor.relevant(entry->bytes,entry->length))continue;
        BigSurfTouch::Packet packet{};
        if(!descriptor.decode(entry->bytes,entry->length,packet)) {++rejected;releaseInput(entry->time,false);continue;}
        if(packet.hasPen) {
            measurePen(packet,entry->time);
            if(frames.pen(packet.pen.range))cancelTouch(entry->time);
            emitPen(packet.pen,entry->time);
        }
        BigSurfTouch::Frame frame{};auto result=frames.accept(packet,frame);
        if(result==BigSurfTouch::Result::Ready) {
            timer->cancelTimeout();partialPackets=0;
            gestures.displayAsleep=display.isAsleep();
            applyGesture(gestures.accept(frame,nanoseconds(entry->time)),entry->time);
            if(frames.active)timer->setTimeoutMS(BigSurfTouch::staleContactMS);
        }
        else if(result==BigSurfTouch::Result::Pending){if(!partialPackets++)timer->setTimeoutMS(100);}
        else if(result==BigSurfTouch::Result::Invalid){++rejected;releaseInput(entry->time,false);}
        ++accepted;
    }
    IOFree(entry,sizeof(Queued));
    setProperty("TouchReports",accepted,32);setProperty("RejectedReports",rejected,32);
    setProperty("TouchDuplicateRecords",frames.duplicates,32);
    setProperty("TouchPenRangeIgnored",frames.penRangeIgnored,32);
    IOLockLock(queueLock);UInt32 drops=overflows;IOLockUnlock(queueLock);
    setProperty("QueueOverflows",drops,32);setProperty("InputReleases",releases,32);
    publishTouch();
}
void BigSurfTouchAdapter::drain(OSObject *owner,IOInterruptEventSource *,int){static_cast<BigSurfTouchAdapter *>(owner)->consume();}
void BigSurfTouchAdapter::expired(OSObject *owner,IOTimerEventSource *) {
    auto self=static_cast<BigSurfTouchAdapter *>(owner);
    AbsoluteTime now;clock_get_uptime(&now);
    // One timer: an incomplete hybrid frame, or contacts left down with no report.
    if(self->frames.assembling){++self->rejected;self->releaseInput(now,false);}
    else if(self->frames.releaseStale()) {
        ++self->staleReleases;self->applyGesture(self->gestures.expire(),now);
        if(self->touch)self->touch->cancelOutput(now);
        self->setProperty("TouchStaleReleases",self->staleReleases,32);self->publishTouch();
    }
}
void BigSurfTouchAdapter::gestureExpired(OSObject *owner,IOTimerEventSource *) {
    auto self=static_cast<BigSurfTouchAdapter *>(owner);
    if(!self->running)return;
    AbsoluteTime now;clock_get_uptime(&now);
    self->applyGesture(self->gestures.timeout(nanoseconds(now)),now);self->publishTouch();
}
bool BigSurfTouchAdapter::prepare(IOService *provider) {
    interface=OSDynamicCast(IOHIDInterface,provider);if(!interface)return false;interface->retain();
    auto parent=interface->getProvider();
    if(!parent||!parent->metaCast("BigSurfI2CHIDDevice")){cleanup();return false;}
    transport=parent;transport->retain();
    auto raw=OSDynamicCast(OSData,transport->getProperty("CapturedReportDescriptor"));
    if(!raw||!descriptor.parse(static_cast<const UInt8 *>(raw->getBytesNoCopy()),raw->getLength())){transport->setProperty("BigSurfAdapterStage","unsupported-descriptor");cleanup();return false;}
    // Tap, drag and edge thresholds in millimetres of this digitizer.
    int64_t widthUm=0,heightUm=0;
    if(BigSurfTouch::touchExtentUm(descriptor,widthUm,heightUm))gestures.config=BigSurfTouch::GestureConfig::forPanel(widthUm,heightUm);
    // The personality may carry the initial one-finger mode; setProperties changes it later.
    for(auto k:settingKeys)if(auto v=OSDynamicCast(OSString,getProperty(k)))
        BigSurfTouch::applySetting(gestures.wanted,gestures.requested,k,v->getCStringNoCopy());
    setProperty("TouchPanelWidthUm",UInt64(gestures.config.widthUm),32);setProperty("TouchPanelHeightUm",UInt64(gestures.config.heightUm),32);
    queue=static_cast<Queued *>(IOMalloc(sizeof(Queued)*queueSize));queueLock=IOLockAlloc();
    loop=IOWorkLoop::workLoop();gate=IOCommandGate::commandGate(this);
    signal=IOInterruptEventSource::interruptEventSource(this,drain);
    timer=IOTimerEventSource::timerEventSource(this,expired);
    gestureTimer=IOTimerEventSource::timerEventSource(this,gestureExpired);
    if(!queue||!queueLock||!loop||!gate||!signal||!timer||!gestureTimer||loop->addEventSource(gestureTimer)!=kIOReturnSuccess||
       loop->addEventSource(gate)!=kIOReturnSuccess||loop->addEventSource(signal)!=kIOReturnSuccess||loop->addEventSource(timer)!=kIOReturnSuccess){cleanup();return false;}
    signal->enable();callbacks.open();
    interest=transport->registerInterest(gIOGeneralInterest,availability,this);
    if(!interest){cleanup();return false;}
    opened=interface->open(this,0,report,nullptr);
    if(!opened){cleanup();return false;}
    setProperty("ConfidenceReported",descriptor.confidence);
    setProperty("PenSupported",descriptor.hasPen);setProperty("TouchSupported",descriptor.hasTouch);
    return true;
}
bool BigSurfTouchAdapter::start(IOService *provider) {
    if(!super::start(provider)||!prepare(provider)){cleanup();return false;}
    if(descriptor.hasPen) {
        tablet=OSTypeAlloc(BigSurfNativePen);
        if(!tablet||!tablet->init(nullptr)||!tablet->attach(this)||!tablet->start(this)){cleanup();return false;}
        tabletStarted=true;
    }
    if(descriptor.hasTouch) {
        touch=OSTypeAlloc(BigSurfNativeTouch);
        if(!touch||!touch->init()||!touch->attach(this)||!touch->start(this)){cleanup();return false;}
        touchStarted=true;
        touch->setBridge(tablet?tablet->pointerChannel():nullptr); // #688 tablet, when present, started above
        // Two-or-more-finger sequences go to VoodooInput, which presents them to the
        // macOS multitouch stack; one-finger sequences never reach it.
        bridge=OSTypeAlloc(BigSurfTouchBridge);
        if(!bridge||!bridge->init()||!bridge->attach(this)||!bridge->start(this)){cleanup();return false;}
        bridgeStarted=true;
        // #474: the first touch on a dark display only wakes it.
        if(auto matching=serviceMatching("IODisplayWrangler")) {
            wranglerMatch=addMatchingNotification(gIOFirstPublishNotification,matching,wranglerPublished,this);
            matching->release();
        }
        publishTouch();BigSurfTouch::publishBindings(this,gestures.custom);
    }
    gate->runAction([](OSObject *owner,void *,void *,void *,void *)->IOReturn {
        auto self=static_cast<BigSurfTouchAdapter *>(owner);self->running=true;self->transport->setProperty("BigSurfAdapterReady",true);self->transport->setProperty("BigSurfAdapterStage","ready");
        IOLockLock(self->queueLock);self->available=self->transport->getProperty("BigSurfInputAvailable")==kOSBooleanTrue;IOLockUnlock(self->queueLock);
        self->consume();return kIOReturnSuccess;
    });
    // Published so the touch agent's matching notification (#79 shell actions) sees a restarted adapter.
    registerService();return true;
}
void BigSurfTouchAdapter::cleanup() {
    if(transport)transport->setProperty("BigSurfAdapterReady",false);
    callbacks.close();
    // remove() waits for a callout in progress; the match goes first so it cannot
    // register a new interest after this one is gone.
    if(wranglerMatch){wranglerMatch->remove();wranglerMatch=nullptr;}
    if(wranglerInterest){wranglerInterest->remove();wranglerInterest=nullptr;}
    if(interest){interest->remove();interest=nullptr;}
    if(interface&&opened){interface->close(this);opened=false;}
    while(!callbacks.drained())IOSleep(1);
    if(gate&&gate->getWorkLoop())gate->runAction([](OSObject *owner,void *,void *,void *,void *)->IOReturn {
        auto self=static_cast<BigSurfTouchAdapter *>(owner);
        if(self->running){AbsoluteTime now;clock_get_uptime(&now);self->releaseInput(now);self->running=false;}
        if(self->timer)self->timer->cancelTimeout();
        if(self->gestureTimer)self->gestureTimer->cancelTimeout();return kIOReturnSuccess;
    });
    if(touch) {
        AbsoluteTime now;clock_get_uptime(&now);touch->closePointer(now);touch->setBridge(nullptr);
        if(touchStarted)touch->terminate(kIOServiceRequired|kIOServiceSynchronous);
        else if(touch->getProvider())touch->detach(this);
        touch->release();touch=nullptr;touchStarted=false;
    }
    if(bridge){if(bridgeStarted)bridge->terminate(kIOServiceRequired|kIOServiceSynchronous);else if(bridge->getProvider())bridge->detach(this);bridge->release();bridge=nullptr;bridgeStarted=false;}
    if(tablet){if(tabletStarted)tablet->terminate(kIOServiceRequired|kIOServiceSynchronous);else if(tablet->getProvider())tablet->detach(this);tablet->release();tablet=nullptr;tabletStarted=false;}
    if(signal){signal->disable();if(signal->getWorkLoop())loop->removeEventSource(signal);signal->release();signal=nullptr;}
    if(timer){timer->cancelTimeout();if(timer->getWorkLoop())loop->removeEventSource(timer);timer->release();timer=nullptr;}
    if(gestureTimer){gestureTimer->cancelTimeout();if(gestureTimer->getWorkLoop())loop->removeEventSource(gestureTimer);gestureTimer->release();gestureTimer=nullptr;}
    if(gate){if(gate->getWorkLoop())loop->removeEventSource(gate);gate->release();gate=nullptr;}
    if(loop){loop->release();loop=nullptr;}
    if(queue){IOFree(queue,sizeof(Queued)*queueSize);queue=nullptr;}
    if(queueLock){IOLockFree(queueLock);queueLock=nullptr;}
    if(interface){interface->release();interface=nullptr;}
    if(transport){transport->release();transport=nullptr;}
}
void BigSurfTouchAdapter::stop(IOService *provider){cleanup();super::stop(provider);}
void BigSurfTouchAdapter::free(){cleanup();super::free();}
