// SPDX-License-Identifier: BSD-3-Clause
#include "StackRuntime.hpp"
#include <sys/CTimeout.hpp>
#include <sys/timeout.h>
#include <libkern/c++/OSArray.h>
#include <libkern/OSAtomic.h>
#include <limits.h>

IOWorkLoop *_fWorkloop=nullptr;
IOCommandGate *_fCommandGate=nullptr;
namespace {
IOService *volatile bindingOwner=nullptr;
OSArray *timers=nullptr;
bool draining=false;
bool bound() {return bindingOwner && _fWorkloop && _fCommandGate && timers;}
bool registered(CTimeout *timer) {return timers && timers->getNextIndexOfObject(timer,0)!=UINT_MAX;}
void removeTimer(CTimeout *timer) {
    timer->isPending=false;
    if(timer->tm) {
        timer->tm->cancelTimeout();timer->tm->disable();
        if(_fWorkloop)_fWorkloop->removeEventSource(timer->tm);
        timer->tm->release();timer->tm=nullptr;
    }
}
}

// The dependency declares this class but leaves metaclass/constructors to its
// owning kext. Supply real registration and explicitly initialized timer state.
OSDefineMetaClass(CTimeout,OSObject)
OSObject *CTimeout::MetaClass::alloc() const {return new CTimeout;}
CTimeout::CTimeout():OSObject(&gMetaClass),tm(nullptr),to_func(nullptr),to_arg(nullptr),isPending(false) {
    gMetaClass.instanceConstructed();
}

bool StackRuntime::bind(IOService *owner,IOWorkLoop *loop,IOCommandGate *gate) {
    if(!owner || !loop || !gate || !loop->inGate() || !OSCompareAndSwapPtr(nullptr,owner,reinterpret_cast<void *volatile *>(&bindingOwner)))return false;
    timers=OSArray::withCapacity(64);
    if(!timers){OSCompareAndSwapPtr(owner,nullptr,reinterpret_cast<void *volatile *>(&bindingOwner));return false;}
    loop->retain();gate->retain();_fWorkloop=loop;_fCommandGate=gate;draining=false;return true;
}
void StackRuntime::drain(IOService *owner) {
    if(bindingOwner!=owner || !bound() || !_fWorkloop->inGate())return;
    draining=true;
    for(unsigned i=0;i<timers->getCount();++i)
        if(auto *timer=OSDynamicCast(CTimeout,timers->getObject(i)))removeTimer(timer);
}
void StackRuntime::unbind(IOService *owner) {
    if(bindingOwner!=owner || !bound() || !_fWorkloop->inGate())return;
    drain(owner);
    // STA_ONLY dependency teardown leaves some timeout fields unfreed. Registry
    // ownership lets us release those objects without dereferencing freed nodes.
    while(timers->getCount()) {
        auto *timer=OSDynamicCast(CTimeout,timers->getObject(0));
        if(timer){timer->to_func=nullptr;timer->to_arg=nullptr;timer->release();}
        timers->removeObject(0);
    }
    timers->release();timers=nullptr;
    IOCommandGate *gate=_fCommandGate;IOWorkLoop *loop=_fWorkloop;
    _fCommandGate=nullptr;_fWorkloop=nullptr;gate->release();loop->release();
    OSCompareAndSwapPtr(owner,nullptr,reinterpret_cast<void *volatile *>(&bindingOwner));
}
bool StackRuntime::idle(){return !bindingOwner && !_fCommandGate && !_fWorkloop && !timers;}

void CTimeout::timeoutOccurred(OSObject *owner,IOTimerEventSource *) {
    auto *timer=OSDynamicCast(CTimeout,owner);
    if(!timer || !bound() || draining || !registered(timer) || !timer->isPending)return;
    timer->isPending=false;
    if(timer->to_func)timer->to_func(timer->to_arg);
}
IOReturn CTimeout::timeout_set(OSObject *,void *storage,void *function,void *argument,void *) {
    auto **pointer=static_cast<CTimeout **>(storage);
    if(!pointer || !function || !bound() || draining || !_fWorkloop->inGate())return kIOReturnNotReady;
    if(!*pointer) {
        auto *timer=new CTimeout;if(!timer)return kIOReturnNoMemory;
        if(!timers->setObject(timer)){timer->release();return kIOReturnNoMemory;}
        *pointer=timer;
    }
    if(!registered(*pointer))return kIOReturnBadArgument;
    removeTimer(*pointer);(*pointer)->to_func=reinterpret_cast<void (*)(void *)>(function);(*pointer)->to_arg=argument;
    return kIOReturnSuccess;
}
IOReturn CTimeout::timeout_add_msec(OSObject *,void *storage,void *,void *milliseconds,void *) {
    auto **pointer=static_cast<CTimeout **>(storage);
    if(!pointer || !*pointer || !milliseconds || !bound() || draining || !_fWorkloop->inGate())return kIOReturnNotReady;
    const int delay=*static_cast<int *>(milliseconds);auto *timer=*pointer;
    if(delay<0 || !registered(timer) || !timer->to_func)return kIOReturnBadArgument;
    if(!timer->tm) {
        timer->tm=IOTimerEventSource::timerEventSource(timer,timeoutOccurred);
        if(!timer->tm)return kIOReturnNoMemory;
        if(_fWorkloop->addEventSource(timer->tm)!=kIOReturnSuccess){timer->tm->release();timer->tm=nullptr;return kIOReturnNoResources;}
    }
    timer->isPending=true;timer->tm->enable();timer->tm->setTimeoutMS(static_cast<unsigned>(delay));return kIOReturnSuccess;
}
IOReturn CTimeout::timeout_del(OSObject *,void *storage,void *,void *,void *) {
    auto **pointer=static_cast<CTimeout **>(storage);
    if(!pointer || !*pointer)return kIOReturnSuccess;
    if(!bound() || !_fWorkloop->inGate() || !registered(*pointer))return kIOReturnNotReady;
    (*pointer)->isPending=false;if((*pointer)->tm)(*pointer)->tm->cancelTimeout();return kIOReturnSuccess;
}
IOReturn CTimeout::timeout_free(OSObject *,void *storage,void *,void *,void *) {
    auto **pointer=static_cast<CTimeout **>(storage);
    if(!pointer || !*pointer)return kIOReturnSuccess;
    if(!bound() || !_fWorkloop->inGate() || !registered(*pointer))return kIOReturnNotReady;
    auto *timer=*pointer;removeTimer(timer);timer->to_func=nullptr;timer->to_arg=nullptr;*pointer=nullptr;
    const auto index=timers->getNextIndexOfObject(timer,0);timers->removeObject(index);timer->release();return kIOReturnSuccess;
}
IOReturn CTimeout::timeout_pending(OSObject *,void *storage,void *,void *,void *) {
    auto **pointer=static_cast<CTimeout **>(storage);
    return pointer && *pointer && bound() && registered(*pointer) && (*pointer)->isPending?kIOReturnSuccess:kIOReturnNotReady;
}

int splnet(){return 1;} // Stack calls are serialized by the bound IOKit gate.
void splx(int){}
void timeout_set(CTimeout **timer,void (*function)(void *),void *argument) {
    if(_fCommandGate)_fCommandGate->runAction(CTimeout::timeout_set,timer,reinterpret_cast<void *>(function),argument);
}
int timeout_add_msec(CTimeout **timer,int delay) {
    return _fCommandGate && delay>=0 && _fCommandGate->runAction(CTimeout::timeout_add_msec,timer,nullptr,&delay)==kIOReturnSuccess;
}
int timeout_add_sec(CTimeout **timer,int seconds) {return seconds>=0 && seconds<=INT_MAX/1000?timeout_add_msec(timer,seconds*1000):0;}
int timeout_add_usec(CTimeout **timer,int microseconds) {return microseconds>=0?timeout_add_msec(timer,microseconds/1000+(microseconds%1000!=0)):0;}
int timeout_del(CTimeout **timer) {return _fCommandGate && _fCommandGate->runAction(CTimeout::timeout_del,timer)==kIOReturnSuccess;}
int timeout_free(CTimeout **timer) {return _fCommandGate && _fCommandGate->runAction(CTimeout::timeout_free,timer)==kIOReturnSuccess;}
int timeout_pending(CTimeout **timer) {return _fCommandGate && _fCommandGate->runAction(CTimeout::timeout_pending,timer)==kIOReturnSuccess;}
int timeout_initialized(CTimeout **timer) {return timer && *timer;}
