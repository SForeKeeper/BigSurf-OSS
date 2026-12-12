// SPDX-License-Identifier: GPL-2.0-or-later
#include "../Pinning.hpp"
#include <assert.h>
#include <stdio.h>
#include <vector>
#include <string>
#include <algorithm>
namespace pin=bsp::pin;
struct Fake {
    bool authorized=true,ready=true,gateBusy=false,found=true,self=false,user=true,alive=true;
    bool stopOK=true,dieDuringStop=false,stillRunning=false,topologyOK=true,topologyBusy=false,queued=false,runningNow=true;
    bool realtimeMode=false;
    bool gate=false,ref=false,mutex=false,held=false,stopped=false,topology=false,sched=false;
    int holdCount=4,initialHolds=4,pri=30,bound=-1,writes=0,blocks=0;
    uint64_t identity=99;
    std::vector<std::string> events;
    uint32_t types[8]={0x40,0x20,0x40,0x20,0x40,0x20,0x40,0x20};
    void log(const char *s){events.emplace_back(s);}
    bool root(){log("root");return authorized;}
    bool enabled(){log("enabled");return ready;}
    bool gateTry(){log("gateTry");if(gateBusy)return false;assert(!gate);gate=true;return true;}
    void gateRelease(){assert(gate && !mutex && !sched && !topology && !held && !stopped);gate=false;log("gateRelease");}
    void *resolve(uint32_t){assert(gate);log("resolve");if(!found)return nullptr;ref=true;return this;}
    void deallocate(void*){assert(ref && !mutex && !sched && !held && !stopped && !topology);ref=false;log("deallocate");}
    bool isSelf(void*){return self;}
    uint64_t tid(void*){return identity;}
    bool userTask(void*){return user;}
    void mutexLock(void*){assert(!mutex && !sched);mutex=true;log("mutexLock");}
    void mutexUnlock(void*){assert(mutex && !sched);mutex=false;log("mutexUnlock");}
    bool active(void*){assert(mutex);return alive;}
    int holds(void*){assert(mutex);return holdCount;}
    void hold(void*){assert(mutex && !held);++holdCount;held=true;log("hold");}
    void release(void*){assert(mutex && held && !stopped && !sched);--holdCount;held=false;log("release");}
    bool stop(void*){assert(held && !mutex && !topology && !sched);log("stop");if(!stopOK)return false;stopped=true;runningNow=stillRunning;if(dieDuringStop)alive=false;return true;}
    void unstop(void*){assert(stopped && held && mutex && !sched);stopped=false;log("unstop");}
    bool topologyTry(){assert(mutex && !sched);log("topologyTry");if(topologyBusy)return false;topology=true;return true;}
    void topologyRelease(){assert(topology && !held && !mutex && !sched);topology=false;log("topologyRelease");}
    bool topologyValid(){assert(topology);return topologyOK;}
    bool select(int32_t cpu,uint32_t klass,uint64_t tid,int32_t &out){assert(topology);return pin::chooseCPU(types,cpu,klass,tid,out);}
    unsigned schedLock(void*){assert(mutex && topology && !sched);sched=true;log("schedLock");return 1;}
    void schedUnlock(void*,unsigned old){assert(sched && old==1);sched=false;log("schedUnlock");}
    bool realtime(void*){assert(sched);return realtimeMode;}
    int priority(void*){assert(sched);return pri;}
    bool runq(void*){assert(sched);return queued;}
    bool running(void*){assert(sched);return runningNow;}
    int32_t binding(void*){assert(sched);return bound;}
    void setBinding(void*,int32_t cpu){assert(sched && topology && !queued && (self || stopped));bound=cpu;++writes;log("write");}
    uint32_t coreClass(int32_t cpu){return cpu<0?0:types[cpu];}
    uint32_t apic(int32_t cpu){return cpu<0?UINT32_MAX:uint32_t(cpu+100);}
    uint32_t generation(){return 7;}
    void blockSelf(){assert(self && !gate && !ref && !mutex && !topology && !sched && !held);++blocks;log("block");}
    void balanced(){assert(!gate && !ref && !mutex && !held && !stopped && !topology && !sched && holdCount==initialHolds);}
};
pin::Request request(uint32_t op=pin::Bind){pin::Request r {};r.version=pin::Version;r.size=sizeof(r);r.operation=op;r.threadPort=50;r.threadID=99;r.targetCPU=2;r.expectedCPU=-1;if(op!=pin::Bind){r.targetCPU=-1;if(op==pin::Query)r.expectedCPU=-2;}return r;}
int run(Fake &f,pin::Request r,pin::Response &out){int e=pin::transact(r,out,f);f.balanced();return e;}
void before(const Fake &f,const char *a,const char *b){auto x=std::find(f.events.begin(),f.events.end(),a),y=std::find(f.events.begin(),f.events.end(),b);assert(x!=f.events.end() && y!=f.events.end() && x<y);}
int main(){
    pin::Response out {};
    {Fake f;assert(run(f,request(),out)==0 && f.bound==2 && f.writes==1 && f.blocks==0);assert(out.threadID==99 && out.apic==102 && out.previousCPU==-1 && out.currentCPU==2 && out.coreClass==0x40);before(f,"stop","topologyTry");before(f,"schedUnlock","unstop");before(f,"unstop","release");before(f,"release","topologyRelease");}
    {Fake f;f.self=true;assert(run(f,request(),out)==0 && f.blocks==1);assert(std::find(f.events.begin(),f.events.end(),"hold")==f.events.end());before(f,"gateRelease","block");}
    {Fake f;f.self=true;f.bound=2;auto r=request();r.expectedCPU=2;assert(run(f,r,out)==0 && !f.blocks);}
    {Fake f;f.bound=3;auto r=request(pin::Query);assert(run(f,r,out)==0 && out.currentCPU==3 && !f.writes);assert(std::find(f.events.begin(),f.events.end(),"stop")==f.events.end());}
    {Fake f;f.bound=3;auto r=request(pin::Unbind);r.expectedCPU=3;assert(run(f,r,out)==0 && f.bound==-1 && out.apic==UINT32_MAX);}
    {Fake f;f.authorized=false;assert(run(f,request(),out)==EPERM && f.events.size()==1);}
    {Fake f;f.ready=false;assert(run(f,request(),out)==ENXIO && !f.writes);}
    {Fake f;f.gateBusy=true;assert(run(f,request(),out)==EBUSY && !f.writes);}
    {Fake f;f.found=false;assert(run(f,request(),out)==ESRCH);}
    {Fake f;f.identity=100;assert(run(f,request(),out)==ESRCH);}
    {Fake f;f.user=false;assert(run(f,request(),out)==ESRCH);}
    {Fake f;f.alive=false;assert(run(f,request(),out)==ESRCH);}
    {Fake f;f.holdCount=f.initialHolds=32767;assert(run(f,request(),out)==EOVERFLOW);}
    {Fake f;f.holdCount=f.initialHolds=-1;assert(run(f,request(),out)==EOVERFLOW);}
    {Fake f;f.stopOK=false;assert(run(f,request(),out)==EINTR && !f.writes);assert(std::find(f.events.begin(),f.events.end(),"unstop")==f.events.end());}
    {Fake f;f.dieDuringStop=true;assert(run(f,request(),out)==ESRCH && !f.writes);before(f,"unstop","release");}
    {Fake f;f.topologyBusy=true;assert(run(f,request(),out)==EBUSY && !f.writes);}
    {Fake f;f.topologyOK=false;assert(run(f,request(),out)==ENXIO && !f.writes);}
    {Fake f;f.realtimeMode=true;assert(run(f,request(),out)==ENOTSUP && !f.writes);}
    {Fake f;f.pri=97;assert(run(f,request(),out)==ENOTSUP && !f.writes);}
    {Fake f;f.queued=true;assert(run(f,request(),out)==EBUSY && !f.writes);}
    {Fake f;f.stillRunning=true;assert(run(f,request(),out)==EBUSY && !f.writes);}
    {Fake f;f.bound=4;assert(run(f,request(),out)==EAGAIN && !f.writes && f.bound==4);}
    {Fake f;f.bound=-3;assert(run(f,request(),out)==ENOTSUP && !f.writes);}
    {Fake f;auto r=request();r.targetClass=pin::Efficiency;assert(run(f,r,out)==ENODEV && !f.writes);}
    {uint32_t types[8]={0x40,0x20,0x40,0x20,0x40,0x20,0x40,0x20};for(unsigned i=0;i<8;++i){int32_t n=-1;assert(pin::chooseCPU(types,-2,pin::Performance,i,n) && n==int32_t((i%4)*2));}}
    for(unsigned mutation=0;mutation<14;++mutation){Fake f;auto r=request();switch(mutation){case 0:r.version=2;break;case 1:--r.size;break;case 2:r.operation=3;break;case 3:r.threadPort=0;break;case 4:r.threadPort=UINT32_MAX;break;case 5:r.threadID=0;break;case 6:r.targetCPU=8;break;case 7:r.targetCPU=-3;break;case 8:r.expectedCPU=-2;break;case 9:r.expectedCPU=8;break;case 10:r.targetClass=1;break;case 11:r.reserved0=1;break;case 12:r.reserved[0]=1;break;case 13:r.reserved[1]=1;break;}assert(run(f,r,out)==EINVAL && !f.writes && f.events.size()==1);}
    {Fake f;auto r=request(pin::Query);r.expectedCPU=-1;assert(run(f,r,out)==EINVAL);}
    {Fake f;auto r=request(pin::Unbind);r.targetCPU=0;assert(run(f,r,out)==EINVAL);}
    assert(pin::validEnvelope(true,56,true,48,0,0));
    assert(!pin::validEnvelope(false,56,true,48,0,0));assert(!pin::validEnvelope(true,55,true,48,0,0));
    assert(!pin::validEnvelope(true,57,true,48,0,0));assert(!pin::validEnvelope(true,56,false,48,0,0));
    assert(!pin::validEnvelope(true,56,true,47,0,0));assert(!pin::validEnvelope(true,56,true,49,0,0));
    assert(!pin::validEnvelope(true,56,true,48,1,0));assert(!pin::validEnvelope(true,56,true,48,0,1));
    puts("PinningTests: transaction authorization, ABI, CAS, topology, migration and hold/stop cleanup passed");
}
