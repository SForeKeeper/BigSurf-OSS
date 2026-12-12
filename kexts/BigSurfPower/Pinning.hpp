// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <sys/errno.h>

namespace bsp { namespace pin {
constexpr uint32_t Version=1;
constexpr int32_t Unbound=-1, ChooseClass=-2;
enum Operation : uint32_t { Query=0, Bind=1, Unbind=2 };
enum CoreClass : uint32_t { Any=0, Efficiency=0x20, Performance=0x40 };
struct Request {
    uint32_t version,size,operation,threadPort;
    uint64_t threadID;
    int32_t targetCPU,expectedCPU;
    uint32_t targetClass,reserved0;
    uint64_t reserved[2];
};
struct Response {
    uint32_t version,size;
    uint64_t threadID;
    int32_t previousCPU,currentCPU;
    uint32_t coreClass,generation,apic,reserved0;
    uint64_t reserved[1];
};
static_assert(sizeof(Request)==56 && offsetof(Request,threadID)==16,"pin request ABI");
static_assert(sizeof(Response)==48 && offsetof(Response,threadID)==8,"pin response ABI");
inline bool validEnvelope(bool input,size_t inputSize,bool output,size_t outputSize,size_t inputIndex,size_t outputIndex) {
    return input && output && inputSize==sizeof(Request) && outputSize==sizeof(Response) && !inputIndex && !outputIndex;
}
inline bool chooseCPU(const uint32_t (&types)[8],int32_t requested,uint32_t klass,uint64_t tid,int32_t &selected) {
    unsigned count=0;int32_t eligible[8] {};
    for(int32_t i=0;i<8;++i)if((requested==ChooseClass || requested==i) &&
       (klass==Any || klass==types[i]))eligible[count++]=i;
    if(!count)return false;selected=eligible[tid%count];return true;
}
inline bool valid(const Request &r) {
    if(r.version!=Version || r.size!=sizeof(r) || !r.threadPort || r.threadPort==UINT32_MAX ||
       !r.threadID || r.reserved0 || r.reserved[0] || r.reserved[1] || r.operation>Unbind)return false;
    if(r.operation==Query)return r.targetCPU==Unbound && r.expectedCPU==ChooseClass && r.targetClass==Any;
    if(r.expectedCPU<Unbound || r.expectedCPU>=8)return false;
    if(r.operation==Unbind)return r.targetCPU==Unbound && r.targetClass==Any;
    if(r.targetClass!=Any && r.targetClass!=Efficiency && r.targetClass!=Performance)return false;
    return (r.targetCPU>=0 && r.targetCPU<8) || (r.targetCPU==ChooseClass && r.targetClass!=Any);
}
// This is the real kernel transaction, shared with the host fault-injection harness.
// Transport methods may sleep only outside schedLock; topologyTry never waits.
// The global gate is a try gate: a target entering this endpoint must return EBUSY
// rather than park in the kernel while its caller waits for its suspension APC.
template<class T> int transact(const Request &r,Response &out,T &t) {
    out={};
    if(!t.root())return EPERM;
    if(!valid(r))return EINVAL;
    if(!t.enabled())return ENXIO;
    if(!t.gateTry())return EBUSY;
    auto thread=t.resolve(r.threadPort);
    if(!thread){t.gateRelease();return ESRCH;}
    int error=0;bool mutex=false,held=false,stopped=false,topology=false,sched=false,migrate=false;
    unsigned interrupts=0;const bool self=t.isSelf(thread);
    do {
        if(t.tid(thread)!=r.threadID || !t.userTask(thread)){error=ESRCH;break;}
        t.mutexLock(thread);mutex=true;
        if(!t.active(thread)){error=ESRCH;break;}
        if(!self && r.operation!=Query) {
            if(t.holds(thread)<0 || t.holds(thread)>=32767){error=EOVERFLOW;break;}
            t.hold(thread);held=true;t.mutexUnlock(thread);mutex=false;
            if(!t.stop(thread)){error=EINTR;break;}
            stopped=true;t.mutexLock(thread);mutex=true;
            if(!t.active(thread) || !t.userTask(thread) || t.tid(thread)!=r.threadID){error=ESRCH;break;}
        }
        if(!t.topologyTry()){error=EBUSY;break;}topology=true;
        if(!t.topologyValid()){error=ENXIO;break;}
        int32_t target=Unbound;
        if(r.operation==Bind && !t.select(r.targetCPU,r.targetClass,r.threadID,target)){error=ENODEV;break;}
        interrupts=t.schedLock(thread);sched=true;
        if(t.realtime(thread) || t.priority(thread)>=97){error=ENOTSUP;break;}
        const int32_t previous=t.binding(thread);
        if(previous<Unbound || previous>=8){error=ENOTSUP;break;}
        if(r.operation!=Query) {
            if(t.runq(thread) || (!self && t.running(thread))){error=EBUSY;break;}
            if(previous!=r.expectedCPU){error=EAGAIN;break;}
            t.setBinding(thread,target);migrate=self && previous!=target;
        }
        out.version=Version;out.size=sizeof(out);out.threadID=r.threadID;
        out.previousCPU=previous;out.currentCPU=r.operation==Query?previous:target;
        out.coreClass=t.coreClass(out.currentCPU);out.generation=t.generation();out.apic=t.apic(out.currentCPU);
    } while(false);
    if(sched)t.schedUnlock(thread,interrupts);
    if(held && !mutex){t.mutexLock(thread);mutex=true;}
    if(stopped)t.unstop(thread);
    if(held)t.release(thread);
    if(mutex)t.mutexUnlock(thread);
    // Own hold is released before topology exclusion, so enqueue sees an online CPU.
    if(topology)t.topologyRelease();
    t.deallocate(thread);t.gateRelease();
    if(!error && migrate)t.blockSelf();
    return error;
}
} }
