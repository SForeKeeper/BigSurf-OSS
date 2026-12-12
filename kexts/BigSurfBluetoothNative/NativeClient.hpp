// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include "RuntimeCore.hpp"
class BigSurfBTNativeClient;
class BigSurfBTNativeInterface;
class BigSurfBTNativeAdapter;
class BigSurfBTNativeIO : public OSObject {
    OSDeclareDefaultStructors(BigSurfBTNativeIO)
public:
    bool configure(BigSurfBTNativeClient *,IOExternalMethodArguments *,bool);
    void finish(IOReturn,uint64_t,const uint8_t *data=nullptr);
    IOReturn wait();
    void reject();
    BigSurfBTNativeClient *client=nullptr;
    uint32_t capacity=0,length=0;
    uint8_t bytes[bigsurfbt::MaxPacket] {};
    bool asynchronous=false;
    IOReturn result=kIOReturnNotReady;
    OSAsyncReference64 reference {};
protected:
    void free() override;
private:
    IOLock *lock=nullptr;
    IOMemoryDescriptor *memory=nullptr;
    bool prepared=false,done=false,ownsPort=false;
};
class BigSurfBTNativeClient : public IOUserClient {
    OSDeclareDefaultStructors(BigSurfBTNativeClient)
public:
    bool initWithTask(task_t,void *,UInt32,OSDictionary *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *) override;
    task_t owningTask() const { return task; }
    bool closing();
    void notify(OSAsyncReference64,IOReturn,uint64_t);
private:
    task_t task=nullptr;
    BigSurfBTNativeInterface *interface=nullptr;
    BigSurfBTNativeAdapter *adapter=nullptr;
    IOLock *lock=nullptr;
    IOLock *transitionLock=nullptr;
    bool closed=false,opened=false;
    void closePipe(bool terminal);
};
