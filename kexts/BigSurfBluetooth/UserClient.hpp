// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOUserClient.h>
#include <IOKit/IOSharedDataQueue.h>
#include <IOKit/IOLocks.h>
#include "Consumer.hpp"
class BigSurfBluetooth;
// Explicit project packet ABI for a privileged consumer. This does not claim
// compatibility with MobileBluetooth or expose a fake native controller.
class BigSurfBTUserClient : public IOUserClient {
    OSDeclareDefaultStructors(BigSurfBTUserClient)
public:
    bool initWithTask(task_t,void *,UInt32,OSDictionary *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *) override;
    IOReturn registerNotificationPort(mach_port_t,UInt32,io_user_reference_t) override;
    IOReturn clientMemoryForType(UInt32,IOOptionBits *,IOMemoryDescriptor **) override;
private:
    BigSurfBluetooth *provider=nullptr;
    IOLock *lock=nullptr;
    IOSharedDataQueue *queue=nullptr;
    bool closed=false,bound=false,overflow=false;
    bool enqueue(const bigsurfbt::RecordHeader &,const uint8_t *);
    void closeBinding();
    static bool receive(OSObject *,uint64_t,bigsurfbt::PacketType,const uint8_t *,size_t);
    static void complete(OSObject *,uint64_t,uint64_t,IOReturn);
    static void changed(OSObject *,const bigsurfbt::Status &);
};
