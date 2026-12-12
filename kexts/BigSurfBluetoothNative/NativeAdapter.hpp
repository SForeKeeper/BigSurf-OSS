// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOTimerEventSource.h>
#include "Consumer.hpp"
class BigSurfBluetooth;
class BigSurfBTNativeInterface;
class BigSurfBTNativeControl;
class BigSurfBTNativeClient;
class BigSurfBTNativeIO;
namespace bigsurfbt {
constexpr unsigned NativeProtocols=4,NativeQueueDepth=32,NativeReadDepth=32,NativeWriteDepth=64;
struct NativePacket { uint32_t length=0; uint8_t bytes[MaxPacket] {}; };
struct NativeProtocol {
    BigSurfBTNativeInterface *service=nullptr;
    BigSurfBTNativeClient *client=nullptr;
    bool inputEnabled=true,outputEnabled=true,draining=false;
    NativePacket packets[NativeQueueDepth] {};
    unsigned head=0,count=0;
    BigSurfBTNativeIO *reads[NativeReadDepth] {};
    unsigned readCount=0;
};
struct NativeWrite {
    uint64_t token=0,generation=0,deadline=0;
    bool issued=false;
    BigSurfBTNativeIO *request=nullptr;
};
template<class Adapter,class LockOps,class Control,class Request>
void runNativeStateChanged(Adapter &,const Status &);
}
class BigSurfBTNativeAdapter : public IOService {
    OSDeclareDefaultStructors(BigSurfBTNativeAdapter)
    template<class Adapter,class LockOps,class Control,class Request>
    friend void bigsurfbt::runNativeStateChanged(Adapter &,const bigsurfbt::Status &);
public:
    IOService *probe(IOService *,SInt32 *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn openProtocol(unsigned,BigSurfBTNativeClient *);
    void closeProtocol(unsigned,BigSurfBTNativeClient *);
    IOReturn writePacket(unsigned,BigSurfBTNativeClient *,const uint8_t *,size_t,BigSurfBTNativeIO *);
    IOReturn readPacket(unsigned,BigSurfBTNativeClient *,BigSurfBTNativeIO *);
    IOReturn channel(unsigned,BigSurfBTNativeClient *,bool,unsigned);
    void cancelRequest(BigSurfBTNativeIO *);
    void fault(IOReturn);
    void shutdown();
    static bool targetBuild();
private:
    BigSurfBluetooth *source=nullptr;
    BigSurfBTNativeControl *control=nullptr;
    IOWorkLoop *loop=nullptr;
    IOLock *lock=nullptr;
    IOTimerEventSource *timer=nullptr;
    bool timerAdded=false,drainingWrites=false;
    unsigned notificationsInFlight=0;
    bool shuttingDown=false,bound=false,servicesPublished=false,linkUp=false;
    bool prepareServices();
    uint64_t droppedPackets=0;
    bigsurfbt::Status current {};
    uint64_t nextToken=0;
    bigsurfbt::NativeProtocol protocols[bigsurfbt::NativeProtocols] {};
    bigsurfbt::NativeWrite writes[bigsurfbt::NativeWriteDepth] {};
    bool receivePacket(uint64_t,bigsurfbt::PacketType,const uint8_t *,size_t);
    void txComplete(uint64_t,uint64_t,IOReturn);
    void stateChanged(const bigsurfbt::Status &);
    void drain(unsigned);
    void drainWrites();
    void kickWrites();
    static void timerAction(OSObject *,IOTimerEventSource *);
    void cancelProtocol(unsigned,BigSurfBTNativeClient *,IOReturn,int direction=-1);
    void publishBinding();
    static bool receive(OSObject *,uint64_t,bigsurfbt::PacketType,const uint8_t *,size_t);
    static void complete(OSObject *,uint64_t,uint64_t,IOReturn);
    static void changed(OSObject *,const bigsurfbt::Status &);
};
