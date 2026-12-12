"""Compile exact legacy polling methods against deterministic transport/PM fakes.

No VirtualSMC SDK is available outside refs; this tests the owned method bodies,
not the unbuilt plugin ABI or IOKit scheduling.
"""
from pathlib import Path
import os
import subprocess
import tempfile
root=Path(__file__).resolve().parents[4]
folder=root/'drivers/TypeCover/BigSurface/BigSurface/BigSurface/SurfaceBattery'
source=(folder/'SurfaceBatteryDriver.cpp').read_text()
methods=source.split('bool SurfaceBatteryDriver::readPresence(',1)[1].split('IOService *SurfaceBatteryDriver::probe(',1)[0]
methods='bool SurfaceBatteryDriver::readPresence('+methods
fixture=r'''
#include "LegacyBatteryState.hpp"
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
using UInt8=uint8_t;using UInt16=uint16_t;using UInt32=uint32_t;using UInt64=uint64_t;
using AbsoluteTime=uint64_t;using IOReturn=int;
constexpr int kIOReturnSuccess=0;
#define BST_UPDATE_QUICK 1000
#define BST_UPDATE_NORMAL 30000
#define BST_UPDATE_QUICK_CNT 5
#define LOG(...) do{}while(0)
#define SUB_ABSOLUTETIME(a,b) (*(a)-=*(b))
#define OSSafeReleaseNULL(x) do{delete (x);(x)=nullptr;}while(0)
void clock_get_uptime(AbsoluteTime *t){*t=1000000000;}
void absolutetime_to_nanoseconds(AbsoluteTime t,UInt64 *n){*n=t;}
void IOSimpleLockLock(int*){}
void IOSimpleLockUnlock(int*){}
struct IOInterruptEventSource{};
struct IOTimerEventSource{unsigned delay=0;void cancelTimeout(){delay=0;}void setTimeoutMS(unsigned ms){delay=ms;}};
struct OSArray{void flushCollection(){}};
struct Nub{
 bool failConnection=false,connected=false,failInformation=false,failStatus=false,failAC=false;
 UInt32 ac=0;unsigned connectionReads=0,informationReads=0,statusReads=0;
 int getBatteryConnection(int,bool *out){++connectionReads;if(failConnection)return -1;*out=connected;return 0;}
 int getBatteryInformation(int,OSArray **out){++informationReads;if(failInformation)return -1;*out=new OSArray;return 0;}
 int getAdaptorStatus(UInt32 *out){if(failAC)return -1;*out=ac;return 0;}
 int getBatteryStatus(int,UInt32 *out,UInt16 *temp){++statusReads;if(failStatus)return -1;UInt32 bst[]={1,100,500,11000};memcpy(out,bst,sizeof(bst));*temp=3000;return 0;}
};
struct BatteryManager{
 struct State{UInt32 designVoltage=11000;bool powerUnitIsWatt=false;};
 struct Info{State state;};struct All{Info btInfo[1];}state;
 unsigned resets=0,information=0,status=0,adapter=0,notifications=0;bool ac=false;
 int lock=0;int *stateLock=&lock;AbsoluteTime lastAccess=0;
 static BatteryManager *getShared(){static BatteryManager m;return &m;}
 bool needUpdateBIX(int){return false;}
 void updateBatteryInfoExtended(int,OSArray *a){if(a)++information;else ++resets;}
 bool updateAdapterStatus(int,UInt32 value){++adapter;ac=value!=0;return ac;}
 void externalPowerNotify(bool){++notifications;}
 void updateBatteryStatus(int,UInt32*){++status;}
 void updateBatteryTemperature(int,UInt16){}
 void informStatusChanged(){}
};
struct SurfaceBatteryDriver{
 bool awake=true,bix_fail=true,power_connected=false,sync=false;int quick_cnt=0;
 BigSurfLegacyBattery::Connection connection;Nub transport;Nub *nub=&transport;
 IOTimerEventSource clock;IOTimerEventSource *timer=&clock;AbsoluteTime last_update=0;
 bool sampleValid=false,connectionValid=false;std::string presence;
 void setProperty(const char *key,bool value){if(!strcmp(key,"BatterySampleValid"))sampleValid=value;if(!strcmp(key,"BatteryConnectionValid"))connectionValid=value;}
 void setProperty(const char*,const char *value){presence=value;}
 bool readPresence(bool&);
 void updateBatteryInformation(IOInterruptEventSource*,int);
 void updateBatteryStatus(IOInterruptEventSource*,int);
 void pollBatteryStatus(IOTimerEventSource*);
};
METHODS
int main(){
 SurfaceBatteryDriver d;auto m=BatteryManager::getShared();
 d.transport.failConnection=true;d.pollBatteryStatus(nullptr);
 assert(!d.sampleValid&&!d.connectionValid&&d.presence=="unknown"&&d.clock.delay==500);
 assert(!m->resets&&!m->information&&!m->status&&!m->adapter&&!m->ac);
 d.transport.failConnection=false;d.pollBatteryStatus(nullptr);
 assert(d.sampleValid&&d.connectionValid&&d.presence=="absent"&&m->resets==1);
 assert(!d.transport.informationReads&&!d.transport.statusReads&&d.clock.delay==30000);
 d.pollBatteryStatus(nullptr);assert(m->resets==1); // absence is not latched
 d.transport.connected=true;d.transport.failInformation=true;d.pollBatteryStatus(nullptr);
 assert(!d.sampleValid&&d.connectionValid&&d.presence=="present"&&d.clock.delay==500&&!m->status);
 d.transport.failInformation=false;d.transport.ac=1;d.pollBatteryStatus(nullptr);
 assert(d.sampleValid&&m->information==1&&m->status==1&&m->ac);
 auto status=m->status,information=m->information,adapter=m->adapter;
 d.transport.failConnection=true;d.pollBatteryStatus(nullptr);
 assert(!d.sampleValid&&!d.connectionValid&&d.clock.delay==500&&m->resets==1);
 assert(m->status==status&&m->information==information&&m->adapter==adapter); // no fabricated cache mutation
 d.transport.failConnection=false;d.pollBatteryStatus(nullptr);
 assert(d.sampleValid&&m->information==information+1&&m->status==status+1);
 d.transport.failStatus=true;d.pollBatteryStatus(nullptr);assert(!d.sampleValid&&d.clock.delay==500);
 d.transport.failStatus=false;d.transport.ac=0xffffffffU;adapter=m->adapter;d.pollBatteryStatus(nullptr);
 assert(!d.sampleValid&&m->adapter==adapter&&d.clock.delay==500);
 d.transport.ac=0;m->state.btInfo[0].state.designVoltage=0;status=m->status;d.pollBatteryStatus(nullptr);
 assert(!d.sampleValid&&m->status==status&&d.clock.delay==500);
 m->state.btInfo[0].state.designVoltage=11000;d.pollBatteryStatus(nullptr);assert(d.sampleValid);
 d.transport.connected=false;d.pollBatteryStatus(nullptr);assert(d.sampleValid&&m->resets==2&&!m->ac);
 d.awake=false;auto reads=d.transport.connectionReads;d.pollBatteryStatus(nullptr);assert(d.transport.connectionReads==reads);
}
'''.replace('METHODS',methods)
assert 'Fake a 100%' not in source and 'bat_missing' not in source
with tempfile.TemporaryDirectory(prefix='bigsurf-legacy-battery-',dir='/tmp') as directory:
    cpp=Path(directory)/'test.cpp';binary=Path(directory)/'test';cpp.write_text(fixture)
    subprocess.run(['c++','-std=c++14','-Wall','-Wextra','-Werror','-Wno-unused-parameter','-fsanitize=address,undefined','-I',str(folder),str(cpp),'-o',str(binary)],check=True,env=dict(os.environ,TMPDIR='/tmp'))
    subprocess.run([str(binary)],check=True)
print('PASS exact legacy polling methods: errors/unknown, absence, BIX failure, reconnect, BST/AC failure, impossible conversion, retry and sleep')
