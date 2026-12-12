// SPDX-License-Identifier: GPL-2.0-or-later
#include "NativeAdapter.hpp"
#include "NativeLinkState.hpp"
#include "NativeInterface.hpp"
#include "NativeControl.hpp"
#include "NativeClient.hpp"
#include "BigSurfBluetooth.hpp"
#include "NativeBuild.hpp"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <libkern/version.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#if !defined(__x86_64__)
#error Native ACIPC facade is verified only for x86_64 25G241
#endif
OSDefineMetaClassAndStructors(BigSurfBTNativeAdapter,IOService)
bool BigSurfBTNativeAdapter::targetBuild() {
    return version_major==25 && version_minor==6 && version_revision==0 &&
        bigsurfbt::hasTargetKernelBuild(version,256);
}
IOService *BigSurfBTNativeAdapter::probe(IOService *provider,SInt32 *score) {
    int requested=0;PE_parse_boot_argn("bigsurfbt-native",&requested,sizeof(requested));
    if(requested!=1 || !targetBuild() || !OSDynamicCast(BigSurfBluetooth,provider))return nullptr;
    return IOService::probe(provider,score);
}
bool BigSurfBTNativeAdapter::start(IOService *provider) {
    auto *device=OSDynamicCast(BigSurfBluetooth,provider);
    int requested=0;PE_parse_boot_argn("bigsurfbt-native",&requested,sizeof(requested));
    if (!device || requested!=1 || !targetBuild() || !IOService::start(provider)) return false;
    source=device; source->retain();
    // Prepare every fallible resource before claiming the exclusive consumer.
    // Failed preparation must not unbind and invalidate the online transport.
    if(!prepareServices()) { shutdown(); return false; }
    const bigsurfbt::Consumer binding={this,receive,complete,changed};
    if(source->bindConsumer(binding)!=kIOReturnSuccess) { shutdown(); return false; }
    bound=true;servicesPublished=true;
    source->setProperty("NativeABIAvailable",true);
    source->setProperty("NativeAdapterStatus","ACIPC pipes published; Intel initialization interoperability unverified");
    source->setProperty("NativeTimeSynchronizationSupported",false);
    source->setProperty("NativeISOMultiplexingSupported",false);
    control->registerService();
    for(auto &pipe:protocols)pipe.service->registerService();
    registerService();return true;
}
bool BigSurfBTNativeAdapter::prepareServices() {
    lock=IOLockAlloc(); loop=IOWorkLoop::workLoop();
    if (!lock || !loop) return false;
    timer=IOTimerEventSource::timerEventSource(this,timerAction);
    if (!timer || loop->addEventSource(timer)!=kIOReturnSuccess) return false;
    timerAdded=true;
    auto *controlService=new BigSurfBTNativeControl;
    if (!controlService) return false;
    if (!controlService->init() || !controlService->configure(this) || !controlService->attach(this)) { controlService->release(); return false; }
    if (!controlService->start(this)) { controlService->detach(this); controlService->release(); return false; }
    control=controlService;
    for (unsigned i=0;i<bigsurfbt::NativeProtocols;++i) {
        auto *service=new BigSurfBTNativeInterface;
        if (!service) return false;
        if (!service->init() || !service->configure(this,i) || !service->attach(this)) { service->release(); return false; }
        if (!service->start(this)) { service->detach(this); service->release(); return false; }
        protocols[i].service=service;
    }
    return true;
}
IOWorkLoop *BigSurfBTNativeAdapter::getWorkLoop() const { return loop; }
void BigSurfBTNativeAdapter::publishBinding() {
    IOLockLock(lock);
    const bool all=!shuttingDown && current.state==bigsurfbt::State::Online &&
        protocols[0].client && protocols[1].client && protocols[2].client;
    IOLockUnlock(lock);
    source->setNativeAdapterBound(all);
}
IOReturn BigSurfBTNativeAdapter::openProtocol(unsigned index,BigSurfBTNativeClient *client) {
    if (index>=bigsurfbt::NativeProtocols || !client) return kIOReturnBadArgument;
    IOLockLock(lock);
    if (shuttingDown || current.state!=bigsurfbt::State::Online) { IOLockUnlock(lock); return kIOReturnNotReady; }
    if (protocols[index].client) { IOLockUnlock(lock); return kIOReturnExclusiveAccess; }
    client->retain(); protocols[index].client=client;
    protocols[index].inputEnabled=true; protocols[index].outputEnabled=true;
    IOLockUnlock(lock); publishBinding();
    source->setProperty("NativeConsumerOpened",true); return kIOReturnSuccess;
}
void BigSurfBTNativeAdapter::cancelProtocol(unsigned index,BigSurfBTNativeClient *client,IOReturn reason,int direction) {
    BigSurfBTNativeIO *requests[bigsurfbt::NativeReadDepth+bigsurfbt::NativeWriteDepth] {};
    IOLockLock(lock);
    const unsigned count=bigsurfbt::collectCancelledProtocolRequests(
        protocols[index],writes,client,direction,requests);
    IOLockUnlock(lock);
    for (unsigned i=0;i<count;++i) { requests[i]->finish(reason,0); requests[i]->release(); }
}
void BigSurfBTNativeAdapter::closeProtocol(unsigned index,BigSurfBTNativeClient *client) {
    if (index>=bigsurfbt::NativeProtocols || !client) return;
    IOLockLock(lock);
    const bool ours=protocols[index].client==client;
    if (ours) protocols[index].client=nullptr;
    IOLockUnlock(lock);
    if (!ours) return;
    cancelProtocol(index,client,kIOReturnAborted); client->release(); publishBinding();
}
IOReturn BigSurfBTNativeAdapter::writePacket(unsigned index,BigSurfBTNativeClient *client,const uint8_t *data,size_t size,BigSurfBTNativeIO *request) {
    if (index>=3 || !request) return kIOReturnUnsupported;
    const bigsurfbt::PacketType types[]={bigsurfbt::PacketType::Command,bigsurfbt::PacketType::ACL,bigsurfbt::PacketType::SCO};
    if (!bigsurfbt::packetLength(types[index],data,size,false)) {
        if (index==2 && bigsurfbt::packetLength(bigsurfbt::PacketType::ISO,data,size,false)) {
            source->setProperty("NativeISOTransferRejected",true); return kIOReturnUnsupported;
        }
        return kIOReturnBadArgument;
    }
    uint64_t deadline=0; clock_interval_to_deadline(5000,kMillisecondScale,&deadline);
    IOLockLock(lock);
    if (shuttingDown || current.state!=bigsurfbt::State::Online) { IOLockUnlock(lock); return kIOReturnNotReady; }
    if (protocols[index].client!=client || !protocols[index].outputEnabled) { IOLockUnlock(lock); return kIOReturnNotOpen; }
    bigsurfbt::NativeWrite *slot=nullptr;
    for (auto &entry:writes) if (!entry.token) { slot=&entry; break; }
    if (!slot || nextToken==UINT64_MAX) { IOLockUnlock(lock); return kIOReturnNoResources; }
    request->retain(); slot->token=++nextToken; slot->generation=current.generation;
    slot->deadline=deadline; slot->request=request; slot->issued=false;
    IOLockUnlock(lock); kickWrites(); return kIOReturnSuccess;
}
void BigSurfBTNativeAdapter::kickWrites() {
    IOTimerEventSource *sourceTimer=nullptr;
    IOLockLock(lock); if (!shuttingDown && timer) { sourceTimer=timer; sourceTimer->retain(); } IOLockUnlock(lock);
    if (sourceTimer) { sourceTimer->setTimeoutMS(1); sourceTimer->release(); }
}
void BigSurfBTNativeAdapter::timerAction(OSObject *object,IOTimerEventSource *) {
    auto *adapter=OSDynamicCast(BigSurfBTNativeAdapter,object); if (adapter) { for (unsigned i=0;i<3;++i) adapter->drain(i); adapter->drainWrites(); }
}
void BigSurfBTNativeAdapter::drainWrites() {
    IOLockLock(lock);
    if (shuttingDown || drainingWrites) { IOLockUnlock(lock); return; }
    drainingWrites=true; IOLockUnlock(lock);
    bool retry=false;
    for (unsigned n=0;n<bigsurfbt::NativeWriteDepth;++n) {
        uint64_t now=0; clock_get_uptime(&now);
        IOLockLock(lock);
        if (shuttingDown || current.state!=bigsurfbt::State::Online) { IOLockUnlock(lock); break; }
        bigsurfbt::NativeWrite *candidate=nullptr;
        for (auto &entry:writes) if (entry.token && !entry.issued && entry.request && (!candidate || entry.token<candidate->token)) candidate=&entry;
        if (!candidate) { IOLockUnlock(lock); break; }
        const uint64_t token=candidate->token,epoch=candidate->generation;
        auto *request=candidate->request; request->retain(); candidate->issued=true;
        const bool expired=now>=candidate->deadline;
        unsigned protocol=0;
        for (;protocol<3;++protocol) if (protocols[protocol].client==request->client) break;
        IOLockUnlock(lock);
        const bigsurfbt::PacketType types[]={bigsurfbt::PacketType::Command,bigsurfbt::PacketType::ACL,bigsurfbt::PacketType::SCO};
        bigsurfbt::SubmitHeader header={bigsurfbt::ABIVersion,protocol<3?types[protocol]:bigsurfbt::PacketType::Command,epoch,token,request->length,0};
        const auto result=expired?kIOReturnTimeout:(protocol>=3?kIOReturnNotOpen:source->submitPacket(this,header,request->bytes));
        BigSurfBTNativeIO *removed=nullptr;
        IOLockLock(lock);
        for (auto &entry:writes) if (entry.token==token && entry.generation==epoch) {
            if (result==kIOReturnNoResources || result==kIOReturnBusy || result==kIOReturnNotReady) {
                if (entry.request) { entry.issued=false; retry=true; }
                else entry={};
            }
            else if (result!=kIOReturnSuccess) { removed=entry.request; entry={}; }
            break;
        }
        IOLockUnlock(lock);
        if (removed) { removed->finish(result,0); removed->release(); }
        request->release();
        if (retry) break;
    }
    IOLockLock(lock); drainingWrites=false;
    for (const auto &entry:writes) if (entry.token && !entry.issued && entry.request) retry=true;
    IOLockUnlock(lock);
    if (retry) kickWrites();
}
void BigSurfBTNativeAdapter::txComplete(uint64_t epoch,uint64_t token,IOReturn result) {
    BigSurfBTNativeIO *request=nullptr;
    IOLockLock(lock);
    for (auto &entry:writes) if (entry.token==token && entry.generation==epoch) { request=entry.request; entry={}; break; }
    IOLockUnlock(lock);
    if (request) { request->finish(result,result==kIOReturnSuccess?request->length:0); request->release(); }
    kickWrites();
}
IOReturn BigSurfBTNativeAdapter::readPacket(unsigned index,BigSurfBTNativeClient *client,BigSurfBTNativeIO *request) {
    if (index>=3 || !request) return kIOReturnUnsupported;
    IOLockLock(lock); auto &pipe=protocols[index];
    if (shuttingDown || current.state!=bigsurfbt::State::Online) { IOLockUnlock(lock); return kIOReturnNotReady; }
    if (pipe.client!=client || !pipe.inputEnabled) { IOLockUnlock(lock); return kIOReturnNotOpen; }
    if (pipe.readCount>=bigsurfbt::NativeReadDepth) { IOLockUnlock(lock); return kIOReturnNoResources; }
    request->retain(); pipe.reads[pipe.readCount++]=request;
    IOLockUnlock(lock); drain(index); return kIOReturnSuccess;
}
void BigSurfBTNativeAdapter::drain(unsigned index) {
    IOLockLock(lock);
    if (protocols[index].draining) { IOLockUnlock(lock); return; }
    protocols[index].draining=true; IOLockUnlock(lock);
    for (unsigned n=0;n<bigsurfbt::NativeQueueDepth;++n) {
        IOLockLock(lock); auto &pipe=protocols[index];
        if (shuttingDown || !pipe.count || !pipe.readCount) { pipe.draining=false; IOLockUnlock(lock); return; }
        auto *request=pipe.reads[0];
        for (unsigned i=1;i<pipe.readCount;++i) pipe.reads[i-1]=pipe.reads[i];
        --pipe.readCount;
        const auto &packet=pipe.packets[pipe.head]; const unsigned length=packet.length;
        const bool fits=length<=request->capacity;
        if (fits) { memcpy(request->bytes,packet.bytes,length); pipe.head=(pipe.head+1)%bigsurfbt::NativeQueueDepth; --pipe.count; }
        IOLockUnlock(lock);
        request->finish(fits?kIOReturnSuccess:kIOReturnNoSpace,fits?length:0,fits?request->bytes:nullptr); request->release();
    }
    IOLockLock(lock); protocols[index].draining=false;
    const bool pending=protocols[index].count && protocols[index].readCount; IOLockUnlock(lock);
    if (pending) kickWrites();
}
bool BigSurfBTNativeAdapter::receivePacket(uint64_t epoch,bigsurfbt::PacketType type,const uint8_t *data,size_t size) {
    if (!bigsurfbt::packetLength(type,data,size,true)) return false;
    const unsigned index=type==bigsurfbt::PacketType::Event?0:type==bigsurfbt::PacketType::ACL?1:type==bigsurfbt::PacketType::SCO?2:3;
    // Unsupported or stale packets are dropped and counted; they are not
    // transport faults (a reset race would otherwise stop the controller).
    if (index>=3) { source->setProperty("NativeISOReceiveUnsupported",true); ++droppedPackets; return true; }
    IOLockLock(lock); auto &pipe=protocols[index];
    if (shuttingDown) { IOLockUnlock(lock); return true; } // Discard a retained callback racing unbind.
    if (epoch!=current.generation) { ++droppedPackets; IOLockUnlock(lock); return true; }
    if (!pipe.client || !pipe.inputEnabled) { IOLockUnlock(lock); return true; }
    if (pipe.count>=bigsurfbt::NativeQueueDepth) { IOLockUnlock(lock); return false; }
    auto &packet=pipe.packets[(pipe.head+pipe.count)%bigsurfbt::NativeQueueDepth];
    packet.length=static_cast<uint32_t>(size); memcpy(packet.bytes,data,size); ++pipe.count;
    IOLockUnlock(lock); drain(index); kickWrites(); return true;
}
void BigSurfBTNativeAdapter::cancelRequest(BigSurfBTNativeIO *request) {
    BigSurfBTNativeIO *removed=nullptr;
    IOLockLock(lock);
    for (auto &pipe:protocols) for (unsigned i=0;i<pipe.readCount;++i) if (pipe.reads[i]==request) {
        removed=pipe.reads[i]; for (unsigned j=i+1;j<pipe.readCount;++j) pipe.reads[j-1]=pipe.reads[j]; --pipe.readCount; break;
    }
    for (auto &entry:writes) if (entry.request==request) { removed=entry.request; entry.request=nullptr; if (!entry.issued) entry={}; break; }
    IOLockUnlock(lock); if (removed) removed->release();
}
IOReturn BigSurfBTNativeAdapter::channel(unsigned index,BigSurfBTNativeClient *client,bool start,unsigned direction) {
    if (index>=3 || direction>1) return kIOReturnUnsupported;
    IOLockLock(lock); auto &pipe=protocols[index];
    if (shuttingDown || current.state!=bigsurfbt::State::Online) { IOLockUnlock(lock); return kIOReturnNotReady; }
    if (pipe.client!=client) { IOLockUnlock(lock); return kIOReturnNotOpen; }
    if (direction==0) pipe.inputEnabled=start; else pipe.outputEnabled=start;
    IOLockUnlock(lock);
    if (!start) cancelProtocol(index,client,kIOReturnAborted,static_cast<int>(direction));
    return kIOReturnSuccess;
}
namespace {
struct NativeLockOps {
    static void lock(IOLock *l){IOLockLock(l);}
    static void unlock(IOLock *l){IOLockUnlock(l);}
    static void wakeup(IOLock *l,void *event){IOLockWakeup(l,event,false);}
};
}
void BigSurfBTNativeAdapter::stateChanged(const bigsurfbt::Status &state) {
    bigsurfbt::runNativeStateChanged<BigSurfBTNativeAdapter,NativeLockOps,BigSurfBTNativeControl,BigSurfBTNativeIO>(*this,state);
}
void BigSurfBTNativeAdapter::fault(IOReturn error) { if (source) source->transportFailed(error); }
bool BigSurfBTNativeAdapter::receive(OSObject *object,uint64_t epoch,bigsurfbt::PacketType type,const uint8_t *data,size_t size) {
    auto *adapter=OSDynamicCast(BigSurfBTNativeAdapter,object); return adapter && adapter->receivePacket(epoch,type,data,size);
}
void BigSurfBTNativeAdapter::complete(OSObject *object,uint64_t epoch,uint64_t token,IOReturn result) {
    auto *adapter=OSDynamicCast(BigSurfBTNativeAdapter,object); if (adapter) adapter->txComplete(epoch,token,result);
}
void BigSurfBTNativeAdapter::changed(OSObject *object,const bigsurfbt::Status &status) {
    auto *adapter=OSDynamicCast(BigSurfBTNativeAdapter,object); if (adapter) adapter->stateChanged(status);
}
void BigSurfBTNativeAdapter::shutdown() {
    if (!lock) return;
    IOLockLock(lock); const bool already=shuttingDown; shuttingDown=true;
    if (!already) while (notificationsInFlight) IOLockSleep(lock,&notificationsInFlight,THREAD_UNINT);
    IOLockUnlock(lock); if (already) return;
    if (timer) timer->cancelTimeout();
    if (timerAdded) { loop->removeEventSource(timer); timerAdded=false; }
    if (timer) { timer->release(); timer=nullptr; }
    for (unsigned i=0;i<bigsurfbt::NativeProtocols;++i) {
        cancelProtocol(i,nullptr,kIOReturnAborted);
        IOLockLock(lock); auto *client=protocols[i].client; protocols[i].client=nullptr; IOLockUnlock(lock);
        if (client) client->release();
        if (protocols[i].service) {
            if(servicesPublished)protocols[i].service->terminate(kIOServiceSynchronous);
            else protocols[i].service->stop(this);
            protocols[i].service->detach(this); protocols[i].service->release(); protocols[i].service=nullptr;
        }
    }
    if (control) {
        if(servicesPublished)control->terminate(kIOServiceSynchronous);else control->stop(this);
        control->detach(this); control->release(); control=nullptr;
    }
    if (bound) {
        bound=false;source->setProperty("NativeABIAvailable",false);
        source->setNativeAdapterBound(false);source->unbindConsumer(this);
    }
}
void BigSurfBTNativeAdapter::stop(IOService *provider) { shutdown(); IOService::stop(provider); }
void BigSurfBTNativeAdapter::free() {
    shutdown();
    if (loop) { loop->release(); loop=nullptr; }
    if (lock) { IOLockFree(lock); lock=nullptr; }
    if (source) { source->release(); source=nullptr; }
    IOService::free();
}
