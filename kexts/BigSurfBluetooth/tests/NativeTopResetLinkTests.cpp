// SPDX-License-Identifier: GPL-2.0-or-later
// Exercises BigSurfBTNativeAdapter's stateChanged and protocol-pipe cancellation
// (NativeLinkState.hpp) with a bound HCI client posting real HCI Event/ACL reads
// and HCI Command writes across CNVi TOP reset Prepare/Complete/Abort, retained
// D3/D0 sleep/wake, client HCI_Reset, and post-reset HCI re-initialisation (#528).
#include "../../BigSurfBluetoothNative/NativeLinkState.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

static unsigned checks;
static void check(bool ok,const char *why){
    ++checks;
    if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}
}

struct LockOps {
    using Lock=std::mutex;
    static void lock(std::mutex *m){m->lock();}
    static void unlock(std::mutex *m){m->unlock();}
    static void wakeup(std::mutex *,void *){}
};

struct Client {
    unsigned retains=1;
    void retain(){++retains;}
    void release(){if(retains)--retains;}
};

struct NativeIO {
    Client *client=nullptr;
    uint32_t capacity=bigsurfbt::MaxPacket,length=0;
    uint8_t bytes[bigsurfbt::MaxPacket] {};
    bool done=false;
    IOReturn result=kIOReturnNotReady;
    uint64_t completedBytes=0;
    unsigned retains=1;
    void retain(){++retains;}
    void release(){if(retains)--retains;}
    void finish(IOReturn r,uint64_t len,const uint8_t *data=nullptr) {
        done=true;
        result=r;
        completedBytes=len;
        if(data && len && data!=bytes)std::memcpy(bytes,data,static_cast<size_t>(len));
    }
};

struct Control {
    unsigned retains=1;
    std::vector<uint32_t> linkDownReasons;
    void retain(){++retains;}
    void release(){if(retains)--retains;}
    void linkDown(uint32_t reason){linkDownReasons.push_back(reason);}
};

struct ProtocolPipe {
    Client *client=nullptr;
    bool inputEnabled=true,outputEnabled=true;
    struct Packet {uint32_t length=0;uint8_t bytes[bigsurfbt::MaxPacket] {};} packets[bigsurfbt::NativePipeQueueDepth] {};
    unsigned head=0,count=0;
    NativeIO *reads[bigsurfbt::NativePipeReadDepth] {};
    unsigned readCount=0;
};

struct WriteSlot {
    uint64_t token=0,generation=0;
    bool issued=false;
    NativeIO *request=nullptr;
};

struct NativeAdapterHarness {
    std::mutex mutex,*lock=&mutex;
    Control controlObj,*control=&controlObj;
    bigsurfbt::Status current {};
    uint64_t nextToken=0;
    unsigned notificationsInFlight=0,kickedWrites=0;
    bool shuttingDown=false,linkUp=false,nativeBound=false;
    ProtocolPipe protocols[bigsurfbt::NativePipeProtocols] {};
    WriteSlot writes[bigsurfbt::NativePipeWriteDepth] {};

    bool openProtocol(unsigned index,Client *c) {
        std::lock_guard<std::mutex> g(mutex);
        if(shuttingDown || current.state!=bigsurfbt::State::Online || protocols[index].client)return false;
        c->retain();
        protocols[index].client=c;
        protocols[index].inputEnabled=protocols[index].outputEnabled=true;
        nativeBound=protocols[0].client && protocols[1].client && protocols[2].client;
        return true;
    }
    bool postRead(unsigned index,Client *c,NativeIO *io) {
        std::lock_guard<std::mutex> g(mutex);
        auto &pipe=protocols[index];
        if(shuttingDown || current.state!=bigsurfbt::State::Online || pipe.client!=c || !pipe.inputEnabled)return false;
        io->retain();
        pipe.reads[pipe.readCount++]=io;
        return true;
    }
    bool queueWrite(unsigned index,Client *c,const uint8_t *data,size_t size,NativeIO *io,bool markIssued=false) {
        const bigsurfbt::PacketType types[]={bigsurfbt::PacketType::Command,bigsurfbt::PacketType::ACL,bigsurfbt::PacketType::SCO};
        if(index>=3 || !bigsurfbt::packetLength(types[index],data,size,false))return false;
        std::lock_guard<std::mutex> g(mutex);
        if(shuttingDown || current.state!=bigsurfbt::State::Online || protocols[index].client!=c)return false;
        for(auto &entry:writes) {
            if(!entry.token) {
                io->retain();
                io->client=c;
                io->length=static_cast<uint32_t>(size);
                std::memcpy(io->bytes,data,size);
                entry.token=++nextToken;
                entry.generation=current.generation;
                entry.issued=markIssued;
                entry.request=io;
                return true;
            }
        }
        return false;
    }
    bool deliverEvent(uint64_t epoch,bigsurfbt::PacketType type,const uint8_t *data,size_t size) {
        if(!bigsurfbt::packetLength(type,data,size,true))return false;
        const unsigned index=type==bigsurfbt::PacketType::Event?0:type==bigsurfbt::PacketType::ACL?1:2;
        NativeIO *reader=nullptr;
        {
            std::lock_guard<std::mutex> g(mutex);
            if(epoch!=current.generation)return true;
            auto &pipe=protocols[index];
            if(!pipe.client || !pipe.readCount)return false;
            reader=pipe.reads[0];
            for(unsigned i=1;i<pipe.readCount;++i)pipe.reads[i-1]=pipe.reads[i];
            --pipe.readCount;
        }
        reader->finish(kIOReturnSuccess,size,data);
        reader->release();
        return true;
    }
    void cancelProtocol(unsigned index,Client *client,IOReturn reason,int direction=-1) {
        NativeIO *requests[bigsurfbt::NativePipeReadDepth+bigsurfbt::NativePipeWriteDepth] {};
        mutex.lock();
        const unsigned count=bigsurfbt::collectCancelledProtocolRequests(
            protocols[index],writes,client,direction,requests);
        mutex.unlock();
        for(unsigned i=0;i<count;++i){requests[i]->finish(reason,0);requests[i]->release();}
    }
    void publishBinding() {
        std::lock_guard<std::mutex> g(mutex);
        nativeBound=!shuttingDown && current.state==bigsurfbt::State::Online &&
                    protocols[0].client && protocols[1].client && protocols[2].client;
    }
    void kickWrites() {++kickedWrites;}
    void stateChanged(bigsurfbt::State s,uint64_t gen,IOReturn err=kIOReturnSuccess) {
        bigsurfbt::Status status {};
        status.state=s;
        status.generation=gen;
        status.lastError=static_cast<uint32_t>(err);
        bigsurfbt::runNativeStateChanged<NativeAdapterHarness,LockOps,Control,NativeIO>(*this,status);
    }
};

// Bound HCI client with pending Event/ACL reads and queued HCI Command writes
// across CNVi TOP reset Prepare -> Complete -> Starting -> Online, followed by
// post-reset HCI_Reset / Command Complete delivery on the new generation.
static void hciClientCancelsAcrossCnviTopResetAndReinitialises() {
    NativeAdapterHarness adapter;
    Client cmdClient,aclClient,scoClient;
    adapter.stateChanged(bigsurfbt::State::Online,1);
    check(adapter.openProtocol(0,&cmdClient) && adapter.openProtocol(1,&aclClient) &&
          adapter.openProtocol(2,&scoClient) && adapter.nativeBound,
          "HCI Command, ACL and SCO pipes bind on generation 1 Online");

    NativeIO eventRead,aclRead,unissuedCmdWrite,issuedAclWrite;
    eventRead.client=&cmdClient;
    aclRead.client=&aclClient;
    const uint8_t readBdAddrCmd[]={0x09,0x10,0x00};
    const uint8_t aclPacket[]={0x40,0x00,0x02,0x00,0xaa,0xbb};
    check(adapter.postRead(0,&cmdClient,&eventRead) && adapter.postRead(1,&aclClient,&aclRead),
          "HCI client posts pending Event and ACL reads");
    check(adapter.queueWrite(0,&cmdClient,readBdAddrCmd,sizeof(readBdAddrCmd),&unissuedCmdWrite,false) &&
          adapter.queueWrite(1,&aclClient,aclPacket,sizeof(aclPacket),&issuedAclWrite,true),
          "HCI client queues one unissued HCI command and one issued ACL transfer");

    // Prepare: stopHardware(State::Recovering, kIOReturnAborted) advances generation 1 -> 2.
    adapter.stateChanged(bigsurfbt::State::Recovering,2,kIOReturnAborted);
    check(eventRead.done && eventRead.result==kIOReturnOffline &&
          aclRead.done && aclRead.result==kIOReturnOffline,
          "Prepare cancels pending HCI Event and ACL reads with kIOReturnOffline");
    check(unissuedCmdWrite.done && unissuedCmdWrite.result==kIOReturnAborted &&
          issuedAclWrite.done && issuedAclWrite.result==kIOReturnOffline,
          "Prepare aborts unissued old-epoch writes and cancels issued client notifications without reusing hardware slot");
    check(adapter.writes[1].issued && adapter.writes[1].request==nullptr,
          "issued hardware DMA slot stays reserved until controller teardown/restart");
    check(adapter.controlObj.linkDownReasons.size()==1 &&
          adapter.controlObj.linkDownReasons[0]==static_cast<uint32_t>(kIOReturnAborted) && !adapter.nativeBound,
          "Prepare emits AppleConvergedIPCControl::linkDown once and drops nativeBound while offline");

    // Complete + pre-start stop + Starting + Online (generations 2 -> 3 -> 4).
    adapter.writes[1]={};
    adapter.stateChanged(bigsurfbt::State::Recovering,2,kIOReturnAborted);
    adapter.stateChanged(bigsurfbt::State::Recovering,3,kIOReturnAborted);
    adapter.stateChanged(bigsurfbt::State::Starting,4,kIOReturnSuccess);
    adapter.stateChanged(bigsurfbt::State::Online,4,kIOReturnSuccess);
    check(adapter.controlObj.linkDownReasons.size()==1 && adapter.nativeBound && adapter.linkUp,
          "Complete -> Starting -> Online emits no duplicate linkDown and restores nativeBound");

    // Stale generation-1 event is dropped; fresh generation-4 HCI_Reset Command Complete is delivered.
    NativeIO postResetRead,postResetWrite;
    postResetRead.client=&cmdClient;
    const uint8_t hciResetCmd[]={0x03,0x0c,0x00};
    check(adapter.postRead(0,&cmdClient,&postResetRead) &&
          adapter.queueWrite(0,&cmdClient,hciResetCmd,sizeof(hciResetCmd),&postResetWrite,false),
          "bluetoothd posts fresh HCI_Reset command and Event read on generation 4");
    const uint8_t resetCompleteEvt[]={0x0e,0x04,0x01,0x03,0x0c,0x00};
    check(adapter.deliverEvent(1,bigsurfbt::PacketType::Event,resetCompleteEvt,sizeof(resetCompleteEvt)) &&
          !postResetRead.done,
          "stale generation-1 HCI event cannot satisfy post-reset HCI client read");
    check(adapter.deliverEvent(4,bigsurfbt::PacketType::Event,resetCompleteEvt,sizeof(resetCompleteEvt)) &&
          postResetRead.done && postResetRead.result==kIOReturnSuccess &&
          postResetRead.completedBytes==sizeof(resetCompleteEvt) && postResetRead.bytes[3]==0x03,
          "generation-4 HCI_Reset Command Complete reaches the HCI client cleanly");
}

// Retained D3/D0 sleep/wake and client-initiated HCI_Reset preserve posted HCI
// client reads without emitting linkDown.
static void retainedSleepAndClientHciResetPreservePostedClientReads() {
    NativeAdapterHarness adapter;
    Client cmdClient,aclClient,scoClient;
    adapter.stateChanged(bigsurfbt::State::Online,1);
    check(adapter.openProtocol(0,&cmdClient) && adapter.openProtocol(1,&aclClient) &&
          adapter.openProtocol(2,&scoClient),"bind HCI client");

    NativeIO postedEventRead;
    postedEventRead.client=&cmdClient;
    check(adapter.postRead(0,&cmdClient,&postedEventRead),"post HCI Event read before D3");

    adapter.stateChanged(bigsurfbt::State::Suspending,1,kIOReturnSuccess);
    adapter.stateChanged(bigsurfbt::State::Suspended,1,kIOReturnSuccess);
    adapter.stateChanged(bigsurfbt::State::Recovering,1,kIOReturnSuccess);
    adapter.stateChanged(bigsurfbt::State::Online,1,kIOReturnSuccess);
    check(!postedEventRead.done && adapter.controlObj.linkDownReasons.empty(),
          "retained D3 -> D0 preserves posted HCI client read without linkDown");

    // Client-initiated HCI_Reset (Recovering+kIOReturnSuccess -> Online generation 2).
    adapter.stateChanged(bigsurfbt::State::Recovering,1,kIOReturnSuccess);
    adapter.stateChanged(bigsurfbt::State::Online,2,kIOReturnSuccess);
    const uint8_t resetCompleteEvt[]={0x0e,0x04,0x01,0x03,0x0c,0x00};
    check(!postedEventRead.done && adapter.controlObj.linkDownReasons.empty() &&
          adapter.deliverEvent(2,bigsurfbt::PacketType::Event,resetCompleteEvt,sizeof(resetCompleteEvt)) &&
          postedEventRead.done && postedEventRead.result==kIOReturnSuccess,
          "client HCI_Reset preserves posted HCI read and delivers Command Complete on generation 2");
}

int main() {
    hciClientCancelsAcrossCnviTopResetAndReinitialises();
    retainedSleepAndClientHciResetPreservePostedClientReads();
    std::printf("PASS NativeTopResetLinkTests checks=%u\n",checks);
}
