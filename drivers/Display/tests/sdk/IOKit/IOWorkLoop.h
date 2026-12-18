#pragma once
#include <IOKit/graphics/IOFramebuffer.h>
#include <mutex>
inline bool &mockLockFailure() { static bool fail=false; return fail; }
inline std::function<void(void *)> &mockBeforeWorkloopAction() { static std::function<void(void *)> f; return f; }
class IOWorkLoop;
class IOEventSource : public OSObject {
public: IOWorkLoop *loop=nullptr; virtual void disable() {};
};
class IOWorkLoop : public OSObject {
public:
 using Action=IOReturn (*)(OSObject *,void *,void *,void *,void *);
 static IOWorkLoop *workLoop(){return mockLockFailure()?nullptr:new IOWorkLoop;}
 IOReturn runAction(Action a,OSObject *o,void *p1=nullptr,void *p2=nullptr,void *p3=nullptr,void *p4=nullptr){if (mockBeforeWorkloopAction()) mockBeforeWorkloopAction()(p1); std::lock_guard<std::recursive_mutex> g(mutex);return a(o,p1,p2,p3,p4);}
 IOReturn addEventSource(IOEventSource *source) { std::lock_guard<std::recursive_mutex> g(mutex); source->retain();source->loop=this;return kIOReturnSuccess; }
 IOReturn removeEventSource(IOEventSource *source) { std::lock_guard<std::recursive_mutex> g(mutex);source->disable();source->loop=nullptr;source->release();return kIOReturnSuccess; }
private: std::recursive_mutex mutex;
};
