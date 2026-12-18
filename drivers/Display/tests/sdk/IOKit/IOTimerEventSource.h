#pragma once
#include <IOKit/IOWorkLoop.h>
inline bool &mockTimerFailure(){static bool fail=false;return fail;}
class IOTimerEventSource;
inline IOTimerEventSource *&mockLastTimer(){static IOTimerEventSource *timer=nullptr;return timer;}
class IOTimerEventSource : public IOEventSource {
public:
 using Action=void (*)(OSObject *,IOTimerEventSource *);
 IOTimerEventSource(OSObject *o,Action a):owner(o),action(a){}
 ~IOTimerEventSource() override {if(mockLastTimer()==this)mockLastTimer()=nullptr;}
 static IOTimerEventSource *timerEventSource(OSObject *o,Action a){if(mockTimerFailure())return nullptr;return mockLastTimer()=new IOTimerEventSource(o,a);}
 IOReturn wakeAtTime(uint64_t value){deadline=value;generation++;if(!pending){pending=true;retain();loop->retain();}return kIOReturnSuccess;}
 IOReturn setTimeoutMS(unsigned ms){return wakeAtTime(uint64_t(ms)*1000000);}
 void cancelTimeout(){generation++;if(pending){pending=false;auto workloop=loop;release();workloop->release();}}
 void disable() override {cancelTimeout();}
 OSObject *owner; Action action; bool pending=false;uint64_t deadline=0;unsigned generation=0,invocation=0;IOWorkLoop *scheduledLoop=nullptr;
};
inline void mockTimerBegin(IOTimerEventSource *timer){timer->pending=false;timer->invocation=timer->generation;timer->scheduledLoop=timer->loop;}
inline IOReturn mockTimerAction(OSObject *obj,void *,void *,void *,void *){auto timer=static_cast<IOTimerEventSource *>(obj);if(timer->generation==timer->invocation)timer->action(timer->owner,timer);return kIOReturnSuccess;}
inline void mockTimerFire(IOTimerEventSource *timer){auto loop=timer->scheduledLoop;loop->runAction(mockTimerAction,timer,reinterpret_cast<void *>(uintptr_t(1)));timer->release();loop->release();}
