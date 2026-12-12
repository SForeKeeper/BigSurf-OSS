// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "RuntimeCore.hpp"
#include <IOKit/IOReturn.h>
#include <string.h>

// Classifies BigSurfBluetooth state transitions and executes protocol-pipe
// cancellation, link-down notification, and HCI read/write queueing for
// BigSurfBTNativeAdapter. Fed by BigSurfBTController::publishState; consumed by
// NativeAdapter.cpp and NativeTopResetLinkTests.cpp (#528).
namespace bigsurfbt {
constexpr unsigned NativePipeProtocols=4,NativePipeQueueDepth=32,NativePipeReadDepth=32,NativePipeWriteDepth=64;

struct NativeLinkDecision {
    bool offline=false;
    bool notifyLinkDown=false;
};

// Retained D3 sleep/wake (Suspending, Suspended+kIOReturnSuccess,
// Recovering+kIOReturnSuccess) and client-owned HCI_Reset
// (Recovering+kIOReturnSuccess) preserve controller state and pending native
// reads. Any stopHardware teardown — including external CNVi TOP reset
// Prepare/Complete/Abort and cold firmware reload (Recovering+kIOReturnAborted),
// full power-off (Suspended+kIOReturnAborted), and faults (Failed) — wipes
// controller HCI state (#528): pending requests are cancelled with
// kIOReturnOffline and LinkDown is emitted once per transition out of Online.
inline NativeLinkDecision evaluateNativeLinkState(bool &linkUp,const Status &state) {
    if(state.state==State::Online) {
        linkUp=true;
        return {false,false};
    }
    const bool retainedTransition=state.state==State::Suspending || state.state==State::Starting ||
        ((state.state==State::Suspended || state.state==State::Recovering) &&
         state.lastError==static_cast<uint32_t>(kIOReturnSuccess));
    if(retainedTransition)return {false,false};
    const bool notify=linkUp;
    linkUp=false;
    return {true,notify};
}

template<class Pipe,class WriteEntry,class Request,class Client>
unsigned collectCancelledProtocolRequests(Pipe &pipe,WriteEntry (&writes)[NativePipeWriteDepth],
                                          Client *client,int direction,
                                          Request *(&out)[NativePipeReadDepth+NativePipeWriteDepth]) {
    unsigned count=0;
    if(direction!=1) {
        for(unsigned i=0;i<pipe.readCount;++i)
            if(!client || pipe.reads[i]->client==client)out[count++]=pipe.reads[i];
        unsigned kept=0;
        for(unsigned i=0;i<pipe.readCount;++i)
            if(client && pipe.reads[i]->client!=client)pipe.reads[kept++]=pipe.reads[i];
        pipe.readCount=kept;
        pipe.head=0;
        pipe.count=0;
    }
    for(auto &entry:writes) {
        if(direction!=0 && entry.request && (!client || entry.request->client==client)) {
            out[count++]=entry.request;
            entry.request=nullptr;
            if(!entry.issued)entry={};
        }
    }
    return count;
}

template<class Adapter,class LockOps,class Control,class Request>
void runNativeStateChanged(Adapter &self,const Status &state) {
    Request *cancelled[NativePipeWriteDepth] {};
    unsigned count=0;
    Control *notificationControl=nullptr;
    LockOps::lock(self.lock);
    const bool changedEpoch=self.current.generation!=state.generation;
    self.current=state;
    if(changedEpoch) {
        self.nextToken=0;
        for(auto &pipe:self.protocols){pipe.head=0;pipe.count=0;}
        for(auto &entry:self.writes) {
            if(entry.request && !entry.issued && entry.generation!=state.generation) {
                cancelled[count++]=entry.request;
                entry={};
            }
        }
    }
    const auto linkDecision=evaluateNativeLinkState(self.linkUp,state);
    if(linkDecision.notifyLinkDown && self.control && !self.shuttingDown) {
        notificationControl=self.control;
        notificationControl->retain();
        ++self.notificationsInFlight;
    }
    LockOps::unlock(self.lock);
    for(unsigned i=0;i<count;++i){cancelled[i]->finish(kIOReturnAborted,0);cancelled[i]->release();}
    if(linkDecision.offline) {
        for(unsigned i=0;i<NativePipeProtocols;++i)self.cancelProtocol(i,nullptr,kIOReturnOffline);
    }
    if(notificationControl) {
        notificationControl->linkDown(state.lastError);
        notificationControl->release();
        LockOps::lock(self.lock);
        --self.notificationsInFlight;
        LockOps::wakeup(self.lock,&self.notificationsInFlight);
        LockOps::unlock(self.lock);
    }
    self.publishBinding();
    if(state.state==State::Online)self.kickWrites();
}

}
